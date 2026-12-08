#include "epass_module.h"
#include "responder.h"
#include "aio_log.h"
#include "aio_util.h"

#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdbool.h>
#include <time.h>

static struct {
    pthread_t thread;
    volatile sig_atomic_t stop;
    bool running;
    uf_event_sink_t *sink;
    sem_t ready; /* 描述符写完后 post，start() 据此才返回，避免过早 bind UDC */
} E;

static void on_ready(void *ctx) { (void)ctx; sem_post(&E.ready); }

static void on_event(void *ctx, usb_responder_event_t evt) {
    (void)ctx;
    static const usb_func_event_t map[] = {
        [USB_RESP_EVT_ENABLE] = UF_EVT_ENABLE,
        [USB_RESP_EVT_DISABLE] = UF_EVT_DISABLE,
        [USB_RESP_EVT_SUSPEND] = UF_EVT_SUSPEND,
        [USB_RESP_EVT_RESUME] = UF_EVT_RESUME,
    };
    E.sink->emit(E.sink, map[evt]);
}

static void *epass_thread(void *arg) {
    (void)arg;
    usb_responder_config_t cfg = {
        .ffs_mount = epass_ops.ffs_mount,
        .stop = &E.stop,
        .on_event = on_event,
        .on_ready = on_ready,
        .verbose = (g_aio_log_level >= AIO_LOG_DEBUG),
    };
    bool ok = usb_responder_run(&cfg);
    if (!ok && !E.stop) {
        log_error("epass: responder exited with error");
        E.sink->emit(E.sink, UF_EVT_FATAL);
    }
    return NULL;
}

static int epass_start(uf_event_sink_t *sink) {
    E.sink = sink;
    E.stop = 0;
    sem_init(&E.ready, 0, 0);
    /* file_ops 单帧最多 ~12KB 局部路径数组（3×4KB），32KB 太紧 */
    if (aio_thread_create(&E.thread, epass_thread, NULL, 64 * 1024) != 0) {
        sem_destroy(&E.ready);
        return -1;
    }
    E.running = true;
    /* 等 responder 线程写完描述符（最多 2s）再返回，manager 才能安全 bind UDC */
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 2;
    if (sem_timedwait(&E.ready, &ts) != 0)
        log_error("epass: descriptor-ready wait timed out");
    sem_destroy(&E.ready);
    return 0;
}

static void epass_stop(void) {
    if (!E.running) return;
    E.stop = 1;
    pthread_join(E.thread, NULL);
    E.running = false;
}

const usb_func_ops_t epass_ops = {
    .name = "epass",
    .ffs_instance = "ffs.epass",
    .ffs_mount = "/dev/ffs-epass",
    .product = "ePass APP Mode",
    .id_product = 0x0203,
    .needs_os_desc = true,
    .start = epass_start,
    .stop = epass_stop,
};
