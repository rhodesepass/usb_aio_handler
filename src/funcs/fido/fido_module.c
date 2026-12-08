/* 替代原 fido_authn main.c：gadget 归统一 gadget 层，UI 归 fido_ui_ipc。 */
#include "fido_module.h"
#include "aio_log.h"
#include "aio_util.h"

#include "crypto.h"
#include "ctaphid.h"
#include "ffs_hid.h"
#include "fido_ui_ipc.h"
#include "storage.h"

#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdlib.h>

static struct {
    pthread_t thread;
    volatile sig_atomic_t stop;
    bool running;
    uf_event_sink_t *sink;
    ffs_hid_t hid;
    ctaphid_t *ctaphid; /* rx_buf 7.6KB，只在 fido 模式期间占用堆 */
    bool crypto_ready;
} F;

static void bus_cb(int evt, void *ctx) {
    (void)ctx;
    static const usb_func_event_t map[] = {
        UF_EVT_ENABLE, UF_EVT_DISABLE, UF_EVT_SUSPEND, UF_EVT_RESUME,
    };
    if (evt >= 0 && evt <= 3 && F.sink)
        F.sink->emit(F.sink, map[evt]);
}

static void *fido_thread(void *arg) {
    (void)arg;
    ffs_hid_run(&F.hid, &F.stop); /* 内部再起 reader 线程，stop 置位后一起收 */
    if (!F.stop && F.sink) {
        log_error("fido: usb loop exited unexpectedly");
        F.sink->emit(F.sink, UF_EVT_FATAL);
    }
    return NULL;
}

static int fido_start(uf_event_sink_t *sink) {
    F.sink = sink;
    F.stop = 0;

    if (!F.crypto_ready) {
        if (!crypto_init()) {
            log_error("fido: crypto_init failed");
            return -1;
        }
        F.crypto_ready = true;
    }
    if (!storage_init()) {
        log_error("fido: storage_init failed (cred dir not writable?)");
        return -1;
    }

    F.ctaphid = calloc(1, sizeof(*F.ctaphid));
    if (!F.ctaphid) return -1;

    if (!ffs_hid_init(&F.hid, fido_ops.ffs_mount)) {
        log_error("fido: ffs_hid_init failed");
        free(F.ctaphid);
        F.ctaphid = NULL;
        return -1;
    }
    ctaphid_init(F.ctaphid, &F.hid, fido_ui_ipc_interface(&F.stop));
    ffs_hid_set_report_cb(&F.hid, ctaphid_on_report, F.ctaphid);
    ffs_hid_set_bus_cb(&F.hid, bus_cb, NULL);

    if (aio_thread_create(&F.thread, fido_thread, NULL, AIO_STACK_DEFAULT) != 0) {
        ffs_hid_close(&F.hid);
        free(F.ctaphid);
        F.ctaphid = NULL;
        return -1;
    }
    F.running = true;
    return 0;
}

static void fido_stop(void) {
    if (!F.running) return;
    F.stop = 1;
    pthread_join(F.thread, NULL);
    ffs_hid_close(&F.hid);
    free(F.ctaphid);
    F.ctaphid = NULL;
    F.running = false;
    F.sink = NULL;
}

const usb_func_ops_t fido_ops = {
    .name = "fido",
    .ffs_instance = "ffs.fido",
    .ffs_mount = "/dev/ffs-fido",
    .product = "ePass FIDO Mode",
    .id_product = 0x0204,
    .needs_os_desc = false,
    .start = fido_start,
    .stop = fido_stop,
};
