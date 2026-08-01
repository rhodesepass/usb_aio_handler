/* 替代 umtprd.c：main/check_running/msgqueue 全部去掉（内核无 mqueue），
 * 定义 usb_gadget.c/inotify.c 引用的全局符号，并接入 usb_aio_handler 模块接口。 */
#include "mtp_module.h"
#include "aio_log.h"
#include "aio_util.h"

#include "buildconf.h"
#include "mtp.h"
#include "usb_gadget.h"
#include "usb_gadget_fct.h"
#include "default_cfg.h"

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
volatile sig_atomic_t shutdown_requested = 0;

static struct {
    pthread_t thread;
    bool running;
    uf_event_sink_t *sink;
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
    if (evt >= 0 && evt <= 3 && MT.sink)
        MT.sink->emit(MT.sink, map[evt]);
}

int mtp_module_create_io_thread(pthread_t * t, void * arg) {
    /* 文件传输缓冲在 mtp_ctx 堆上，栈只有协议解析帧 */
    return aio_thread_create(t, io_thread, arg, 64 * 1024);
}

int mtp_module_create_inotify_thread(pthread_t * t, void *(*fn)(void *), void * arg) {
    return aio_thread_create(t, fn, arg, AIO_STACK_DEFAULT);
}

static void sigusr1_noop(int sig) { (void)sig; }

static void *mtp_thread(void *arg) {
    (void)arg;
    prctl(PR_SET_NAME, (unsigned long)"mtp_ep0");

    int failed = 1;
    mtp_context = mtp_init_responder();
    if (mtp_context) {
        mtp_load_config_file(mtp_context, UMTPR_CONF_FILE);
        /* 断开后的重连由 manager 状态机负责（回 greeter 重选），这里跑一轮就退 */
        mtp_context->usb_cfg.loop_on_disconnect = 0;

        usb_gadget * usb_ctx = init_usb_mtp_gadget(mtp_context);
        /* init_usb_mtp_gadget 内部已把描述符写入 ep0，此刻 ffs 就绪，放行 start() */
        mark_ready();
        if (usb_ctx) {
            mtp_set_usb_handle(mtp_context, usb_ctx, mtp_context->usb_cfg.usb_max_packet_size);
            handle_ffs_ep0(usb_ctx);
            deinit_usb_mtp_gadget(usb_ctx);
            failed = 0;
        } else {
            log_error("mtp: init_usb_mtp_gadget failed");
        }

        if (mtp_context->fs_db) {
            deinit_fs_db(mtp_context->fs_db);
            mtp_context->fs_db = 0;
        }
        mtp_deinit_responder(mtp_context);
        mtp_context = NULL;
    } else {
        log_error("mtp: mtp_init_responder failed");
    }
    mark_ready(); /* 任何早退路径也要放行 start()，别让它干等超时 */

    if (!shutdown_requested && MT.sink) {
        /* 正常结束（host 40s 未枚举 select 超时）或出错：都交给 manager 回 greeter */
        log_info("mtp: session ended (failed=%d)", failed);
        MT.sink->emit(MT.sink, UF_EVT_FATAL);
    }
    sem_post(&MT.done);
    return NULL;
}

static int mtp_pre_start(void) {
    /* 复刻 usbctl mtp_start 的 conf 选择：按 /sd 真实挂载状态选 conf，
     * 不再看 /tmp/sd_mounted 标志文件 */
    const char *src = aio_sd_mounted()
        ? "/etc/umtprd/umtprd_sd.conf" : "/etc/umtprd/umtprd_nosd.conf";
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "cp %s /etc/umtprd/umtprd.conf", src);
    if (system(cmd) != 0)
        log_info("mtp: conf copy failed (%s), using existing umtprd.conf", src);
    return 0;
}

static int mtp_start(uf_event_sink_t *sink) {
    struct sigaction sa = { 0 };
    sa.sa_handler = sigusr1_noop;
    sigaction(SIGUSR1, &sa, NULL); /* pthread_kill 打断阻塞 I/O 用，不能缺省杀进程 */

    MT.sink = sink;
    shutdown_requested = 0;
    MT.ready_posted = false;
    sem_init(&MT.ready, 0, 0);
    sem_init(&MT.done, 0, 0);
    if (aio_thread_create(&MT.thread, mtp_thread, NULL, 64 * 1024) != 0) {
        sem_destroy(&MT.ready);
        sem_destroy(&MT.done);
        return -1;
    }
    MT.running = true;
    /* 等描述符写完（最多 3s，umtprd 初始化含 fs_db 扫描比 epass 慢）再返回，manager 才能 bind UDC */
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 3;
    if (sem_timedwait(&MT.ready, &ts) != 0)
        log_error("mtp: descriptor-ready wait timed out");
    sem_destroy(&MT.ready);
    return 0;
}

static void mtp_stop(void) {
    if (!MT.running) return;
    shutdown_requested = 1;
    /* 戳一下，打断可能阻塞在 ep 读写上的 I/O。但不能只靠这一发：信号若赶在
     * ep0 线程进入 select 之前送达，就被 no-op handler 吃掉了 —— 真正保底的是
     * handle_ffs_ep0 里 1s 的 select 超时。 */
    pthread_kill(MT.thread, SIGUSR1);

    /* 带超时地回收：stop() 是 manager 主循环同步调用的，在这儿无限期 join
     * 等于把整个状态机(切换 + ctl socket)一起赔进去。 */
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 6;
    int rc;
    while ((rc = sem_timedwait(&MT.done, &ts)) != 0 && errno == EINTR)
        ;
    if (rc != 0) {
        /* 宁可泄漏一个线程，也不能让 manager 死掉：至少 USB 还能切回 greeter */
        log_error("mtp: ep0 线程 6s 未退出，detach 放弃回收");
        pthread_detach(MT.thread);
    } else {
        pthread_join(MT.thread, NULL);
        sem_destroy(&MT.done);
    }
    MT.running = false;
    MT.sink = NULL;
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
