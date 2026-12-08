/*
 * fido_ui_t 的 IPC 实现 —— 替代原 ui.c 的自绘屏幕/按键。
 * user presence 确认改为让 drm_app_neo 弹确认框，本线程（USB 协议线程）
 * 100ms 节拍轮询结果，期间按 CTAPHID 规范持续发 KEEPALIVE。
 */
#include "fido_ui_ipc.h"
#include "fido_ui.h"
#include "aio_log.h"
#include "ui_ipc.h"

#include <signal.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#define FIDO_UP_TIMEOUT_MS 30000
#define TICK_MS 100
#define POLL_EVERY_N_TICK 3 /* 300ms 查一次结果，降低 IPC 压力 */

static volatile sig_atomic_t *g_stop; /* fido 模块 stop 标志（拔线/切换时提前退出） */

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int request_presence(void *ctx, const char *rp, const char *user,
                            fido_keepalive_fn keepalive, void *ka_ctx) {
    (void)ctx;

    char desc[128];
    if (rp && user)
        snprintf(desc, sizeof(desc), "站点: %s\n账户: %s", rp, user);
    else if (rp)
        snprintf(desc, sizeof(desc), "站点: %s", rp);
    else
        snprintf(desc, sizeof(desc), "确认本次操作?");

    ui_ipc_client_t c = { .fd = -1 };
    if (ui_ipc_connect(&c) != 0) {
        log_info("fido_ui: drm_app_neo unreachable, deny");
        return FIDO_UP_DENIED;
    }
    uint32_t session = 0;
    int rc = ui_ipc_confirm_start(&c, "FIDO 身份验证", desc, FIDO_UP_TIMEOUT_MS, &session);
    if (rc != 0) {
        /* -2 = 屏上已有别的弹窗：给主机干净的拒绝，而不是干等 */
        log_info("fido_ui: confirm start failed (%d), deny", rc);
        ui_ipc_disconnect(&c);
        return FIDO_UP_DENIED;
    }

    int result = FIDO_UP_DENIED;
    int64_t deadline = now_ms() + FIDO_UP_TIMEOUT_MS;
    for (int tick = 0;; tick++) {
        if (g_stop && *g_stop) {
            ui_ipc_session_cancel(&c, session);
            result = FIDO_UP_DENIED;
            break;
        }
        if (now_ms() >= deadline) {
            ui_ipc_session_cancel(&c, session);
            result = FIDO_UP_TIMEOUT;
            break;
        }
        if (keepalive) keepalive(ka_ctx, FIDO_KA_UPNEEDED);

        if (tick % POLL_EVERY_N_TICK == 0) {
            uint32_t state = UIX_PENDING, choice = 0;
            if (ui_ipc_session_poll(&c, session, &state, &choice) != 0) {
                result = FIDO_UP_DENIED; /* drm 挂了 */
                break;
            }
            if (state == UIX_CONFIRMED) { result = FIDO_UP_CONFIRMED; break; }
            if (state == UIX_TIMEOUT)   { result = FIDO_UP_TIMEOUT; break; }
            if (state != UIX_PENDING)   { result = FIDO_UP_DENIED; break; }
        }
        usleep(TICK_MS * 1000);
    }
    ui_ipc_disconnect(&c);
    log_info("fido_ui: presence result = %d", result);
    return result;
}

static const fido_ui_t g_fido_ui_ipc = {
    .request_presence = request_presence,
    .ctx = NULL,
};

const fido_ui_t *fido_ui_ipc_interface(volatile sig_atomic_t *stop) {
    g_stop = stop;
    return &g_fido_ui_ipc;
}
