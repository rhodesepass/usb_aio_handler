/* 替代 umtprd.c：main/check_running/msgqueue 全部去掉（内核无 mqueue），
 * 定义 usb_gadget.c/inotify.c 引用的全局符号，并接入 usb_aio_handler 模块接口。 */
#include "buildconf.h"
#include "mtp_module.h"
#include "aio_log.h"
#include "aio_util.h"

#include "mtp.h"
#include "usb_gadget.h"
#include "usb_gadget_fct.h"

#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

mtp_ctx * mtp_context;
atomic_bool shutdown_requested = 0;

static struct {
    pthread_t thread;
    bool running;
    uf_event_sink_t sink; /* Manager reuses its own sink for the next function. */
    bool initialized;
    sem_t ready;      /* 描述符写完后 post，start() 据此才返回，避免过早 bind UDC */
    bool ready_posted;
    sem_t done;       /* ep0 线程退出前 post，stop() 据此做带超时的回收 */
} MT;

static void mark_ready(void) {
    if (!MT.ready_posted) { MT.ready_posted = true; sem_post(&MT.ready); }
}

/* 原 umtprd.c 的 io_thread（usb_gadget.c extern 引用） */
void* io_thread(void* arg)
{
    usb_gadget * ctx = (usb_gadget *)arg;
    prctl(PR_SET_NAME, (unsigned long)"mtp_io");
    while (is_usb_up(ctx))
    {
        if (mtp_incoming_packet(mtp_context) < 0)
            ctx->stop = 1;
    }
    return NULL;
}

void mtp_module_bus_event(int evt) {
    static const usb_func_event_t map[] = {
        UF_EVT_ENABLE, UF_EVT_DISABLE, UF_EVT_SUSPEND, UF_EVT_RESUME,
    };
    if (evt >= 0 && evt <= 3 && !shutdown_requested && MT.sink.emit)
        MT.sink.emit(&MT.sink, map[evt]);
}

int mtp_module_create_io_thread(pthread_t * t, void * arg) {
    /* 文件传输缓冲在 mtp_ctx 堆上，栈只有协议解析帧 */
    return aio_thread_create(t, io_thread, arg, 64 * 1024);
}

int mtp_module_create_inotify_thread(pthread_t * t, void *(*fn)(void *), void * arg) {
    return aio_thread_create(t, fn, arg, AIO_STACK_DEFAULT);
}

static void sigusr1_noop(int sig) { (void)sig; }

/* A single signal can arrive just before a blocking FunctionFS call.
 * Retry the wakeup without cancelling the worker inside a database
 * operation or closing an endpoint it may still use. */
void mtp_join_worker(pthread_t thread)
{
    while (pthread_tryjoin_np(thread, NULL) == EBUSY) {
        pthread_kill(thread, SIGUSR1);
        usleep(10000);
    }
}

static void *mtp_thread(void *arg) {
    (void)arg;
    prctl(PR_SET_NAME, (unsigned long)"mtp_ep0");

    int failed = 1;
    mtp_context = mtp_init_responder();
    if (mtp_context) {
        if (mtp_load_volumes(mtp_context) || shutdown_requested) {
            log_error("mtp: storage configuration unavailable");
            goto cleanup;
        }
        /* 断开后的重连由 manager 状态机负责（回 greeter 重选），这里跑一轮就退 */
        mtp_context->usb_cfg.loop_on_disconnect = 0;

        usb_gadget * usb_ctx = init_usb_mtp_gadget(mtp_context);
        /* init_usb_mtp_gadget 内部已把描述符写入 ep0，此刻 ffs 就绪，放行 start() */
        MT.initialized = usb_ctx != NULL;
        mark_ready();
        if (usb_ctx) {
            mtp_set_usb_handle(mtp_context, usb_ctx, mtp_context->usb_cfg.usb_max_packet_size);
            if (!shutdown_requested) handle_ffs_ep0(usb_ctx);
            deinit_usb_mtp_gadget(usb_ctx);
            failed = 0;
        } else {
            log_error("mtp: init_usb_mtp_gadget failed");
        }

cleanup:
        mtp_deinit_responder(mtp_context);
        mtp_context = NULL;
    } else {
        log_error("mtp: mtp_init_responder failed");
    }
    mark_ready(); /* 任何早退路径也要放行 start()，别让它干等超时 */

    if (MT.initialized && !shutdown_requested && MT.sink.emit) {
        /* 正常结束（host 40s 未枚举 select 超时）或出错：都交给 manager 回 greeter */
        log_info("mtp: session ended (failed=%d)", failed);
        MT.sink.emit(&MT.sink, UF_EVT_FATAL);
    }
    sem_post(&MT.done);
    return NULL;
}

/* Only the manager changes running and reaps workers. The legacy responder
 * uses one global context, so a timed out worker must keep ownership until
 * it has stopped every callback and signalled done. */
static int reap_mtp(bool wait) {
    if (!MT.running) return 0;
    struct timespec ts;
    if (wait) {
        if (clock_gettime(CLOCK_REALTIME, &ts)) return -1;
        ts.tv_sec += 6;
    }
    int rc;
    do {
        rc = wait ? sem_timedwait(&MT.done, &ts) : sem_trywait(&MT.done);
    } while (rc && errno == EINTR);
    if (rc) return -1;
    if (pthread_join(MT.thread, NULL)) return -1;
    sem_destroy(&MT.done);
    sem_destroy(&MT.ready);
    MT.running = false;
    return 0;
}

static void mtp_stop(void);

static int mtp_pre_start(void) {
    return reap_mtp(false);
}

static int mtp_start(uf_event_sink_t *sink) {
    if (reap_mtp(false)) {
        log_error("mtp: previous session still stopping");
        return -1;
    }
    struct sigaction sa = { 0 };
    sa.sa_handler = sigusr1_noop;
    if (sigaction(SIGUSR1, &sa, NULL)) return -1; /* pthread_kill 打断阻塞 I/O 用，不能缺省杀进程 */

    MT.sink = *sink;
    MT.initialized = false;
    shutdown_requested = 0;
    MT.ready_posted = false;
    if (sem_init(&MT.ready, 0, 0)) return -1;
    if (sem_init(&MT.done, 0, 0)) {
        sem_destroy(&MT.ready);
        return -1;
    }
    if (aio_thread_create(&MT.thread, mtp_thread, NULL, 64 * 1024) != 0) {
        sem_destroy(&MT.ready);
        sem_destroy(&MT.done);
        return -1;
    }
    MT.running = true;
    /* 等描述符写完（最多 3s，umtprd 初始化含 fs_db 扫描比 epass 慢）再返回，manager 才能 bind UDC */
    struct timespec ts;
    int rc = clock_gettime(CLOCK_REALTIME, &ts);
    if (!rc) {
        ts.tv_sec += 3;
        do {
            rc = sem_timedwait(&MT.ready, &ts);
        } while (rc && errno == EINTR);
    }
    if (rc || !MT.initialized) {
        log_error("mtp: descriptors unavailable");
        mtp_stop();
        return -1;
    }
    return 0;
}

static void mtp_stop(void) {
    if (!MT.running) return;
    shutdown_requested = 1;
    pthread_kill(MT.thread, SIGUSR1);
    if (reap_mtp(true))
        log_error("mtp: shutdown incomplete, deferring the next MTP session");
}

const usb_func_ops_t mtp_ops = {
    .name = "mtp",
    .ffs_instance = "ffs.mtp",
    .ffs_mount = "/dev/ffs-mtp",
    .product = "ePass MTP Mode",
    .id_product = 0x0200,
    .needs_os_desc = false,
    .pre_start = mtp_pre_start,
    .start = mtp_start,
    .stop = mtp_stop,
};
