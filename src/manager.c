#include "manager.h"
#include "aio_log.h"
#include "ctl_sock.h"
#include "gadget.h"
#include "ui_ipc.h"
#include "usb_func.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

typedef enum {
    ST_GREETER = 0, /* greeter 已绑，等 ENABLE */
    ST_ASKING,      /* 已发 UI 会话，greeter 保持枚举（P4 接通） */
    ST_ACTIVE,      /* 选定功能已绑 */
    ST_SNOOZE,      /* 用户拒绝，greeter 保持枚举但不再弹窗 */
    ST_NONE,        /* 已让出 UDC（usbctl serial/rndis） */
} mgr_state_t;

static const char *state_name(mgr_state_t s) {
    static const char *n[] = { "GREETER", "ASKING", "ACTIVE", "SNOOZE", "NONE" };
    return n[s];
}

typedef struct {
    uint32_t gen;
    uint8_t id;
    uint8_t evt;
} evt_msg_t;

static struct {
    mgr_state_t state;
    int current;         /* usb_func_id_t，-1 = 无 */
    uint32_t gen;
    int evt_pipe[2];
    int ctl_fd;
    int timerfd;         /* SUSPEND 持续计时 */
    bool suspended;
    bool gadget_ready;
    bool host_up;        /* greeter 收到 ENABLE 且未 DISABLE */
    uint32_t suspend_timeout_ms;
    uf_event_sink_t sink;
    volatile int stop;
    /* UIX 会话（ASKING 态） */
    ui_ipc_client_t ui;
    uint32_t ask_session;
    int64_t next_ask_ms; /* drm 未就绪/冲突时的重试节流 */
} M = { .current = -1, .evt_pipe = { -1, -1 }, .ctl_fd = -1, .timerfd = -1,
        .ui = { .fd = -1 } };

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void manager_request_stop(void) { M.stop = 1; }

/* ---- 模块事件入口（模块线程调用） ---- */
static void sink_emit(uf_event_sink_t *sink, usb_func_event_t evt) {
    evt_msg_t m = { .gen = sink->gen, .id = (uint8_t)sink->id, .evt = (uint8_t)evt };
    ssize_t w = write(M.evt_pipe[1], &m, sizeof(m));
    (void)w; /* 管道满就丢，manager 靠状态自洽 */
}

static void arm_suspend_timer(void) {
    struct itimerspec its = { 0 };
    its.it_value.tv_sec = M.suspend_timeout_ms / 1000;
    its.it_value.tv_nsec = (M.suspend_timeout_ms % 1000) * 1000000L;
    timerfd_settime(M.timerfd, 0, &its, NULL);
}

static void disarm_suspend_timer(void) {
    struct itimerspec its = { 0 };
    timerfd_settime(M.timerfd, 0, &its, NULL);
}

/* ---- UIX 会话 ---- */
static void end_ask(bool cancel_remote) {
    if (M.ask_session) {
        if (cancel_remote)
            ui_ipc_session_cancel(&M.ui, M.ask_session);
        M.ask_session = 0;
    }
    ui_ipc_disconnect(&M.ui);
}

static uint32_t compiled_func_mask(void) {
    uint32_t mask = UIX_FUNC_MASK_CHARGE_ONLY;
    if (usb_func_table[USB_FUNC_MTP]) mask |= UIX_FUNC_MASK_MTP;
    if (usb_func_table[USB_FUNC_EPASS]) mask |= UIX_FUNC_MASK_EPASS;
    if (usb_func_table[USB_FUNC_FIDO]) mask |= UIX_FUNC_MASK_FIDO;
    return mask;
}

static void try_ask(void) {
    if (M.next_ask_ms > now_ms()) return;
    M.next_ask_ms = now_ms() + 2000;

    if (ui_ipc_connect(&M.ui) != 0) {
        log_debug("ask: drm_app_neo unreachable, retrying");
        return;
    }
    /* 60s 无人操作由 drm 侧超时收屏 */
    int rc = ui_ipc_usb_select_start(&M.ui, compiled_func_mask(), 60000, &M.ask_session);
    if (rc == 0) {
        log_info("ask: UI session %u started", M.ask_session);
        M.state = ST_ASKING;
    } else {
        /* -2 = 屏上已有别的弹窗，稍后重试；其他失败同样节流重试 */
        log_info("ask: start failed (%d)", rc);
        ui_ipc_disconnect(&M.ui);
    }
}

static int switch_to(usb_func_id_t id);

static void on_ask_result(void) {
    uint32_t state = UIX_PENDING, choice = 0;
    int rc = ui_ipc_session_poll(&M.ui, M.ask_session, &state, &choice);
    if (rc != 0) {
        log_info("ask: poll failed (%d), snooze", rc);
        end_ask(false);
        M.state = ST_SNOOZE;
        return;
    }
    if (state == UIX_PENDING) return;

    end_ask(false); /* 终态已被取走，drm 侧会话已释放 */
    if (state == UIX_CONFIRMED) {
        switch (choice) {
            case UIX_USB_CHOICE_MTP:   switch_to(USB_FUNC_MTP); return;
            case UIX_USB_CHOICE_EPASS: switch_to(USB_FUNC_EPASS); return;
            case UIX_USB_CHOICE_FIDO:  switch_to(USB_FUNC_FIDO); return;
            case UIX_USB_CHOICE_CHARGE_ONLY:
            default:
                break;
        }
    }
    /* 拒绝/超时/取消/仅充电：本次插入不再打扰 */
    log_info("ask: user declined (state=%u choice=%u), snooze", state, choice);
    M.state = ST_SNOOZE;
}

/* ---- 切换 ---- */
static void stop_current(void) {
    if (M.current < 0) return;
    gadget_unbind_udc(); /* 先解绑：阻塞的 ep I/O 拿到 -ESHUTDOWN 才能收线程 */
    usb_func_table[M.current]->stop();
    M.current = -1;
    M.suspended = false;
    disarm_suspend_timer();
}

static int switch_to(usb_func_id_t id) {
    const usb_func_ops_t *ops = usb_func_table[id];
    if (!ops) {
        log_error("switch: func %d not compiled in", id);
        return -1;
    }
    log_info("switch: -> %s", ops->name);
    end_ask(true); /* 屏上还挂着选择框就撤掉 */
    M.host_up = false; /* 重新枚举后由新 ENABLE 置位 */
    stop_current();

    if (!M.gadget_ready) {
        if (gadget_init() != 0) return -1;
        M.gadget_ready = true;
    }

    gadget_func_cfg_t cfg = {
        .ffs_instance = ops->ffs_instance,
        .ffs_mount = ops->ffs_mount,
        .product = ops->product,
        .id_product = ops->id_product,
        .os_desc = ops->needs_os_desc,
    };
    if (gadget_prepare(&cfg) != 0) goto fail;
    if (ops->pre_start && ops->pre_start() != 0) goto fail;

    M.gen++;
    M.sink.emit = sink_emit;
    M.sink.gen = M.gen;
    M.sink.id = id;
    if (ops->start(&M.sink) != 0) goto fail;
    if (gadget_bind_udc() != 0) {
        ops->stop();
        goto fail;
    }
    M.current = (int)id;
    M.state = (id == USB_FUNC_GREETER) ? ST_GREETER : ST_ACTIVE;
    log_info("switch: %s up, state=%s", ops->name, state_name(M.state));
    return 0;

fail:
    log_error("switch: %s failed, teardown", ops->name);
    gadget_teardown_all();
    M.gadget_ready = false;
    if (id != USB_FUNC_GREETER) {
        log_info("switch: falling back to greeter");
        return switch_to(USB_FUNC_GREETER);
    }
    M.state = ST_NONE;
    return -1;
}

/* ---- 模块事件处理 ---- */
static void on_func_event(const evt_msg_t *m) {
    if (m->gen != M.gen) {
        log_debug("evt: stale (gen %u != %u), drop", m->gen, M.gen);
        return;
    }
    static const char *en[] = { "ENABLE", "DISABLE", "SUSPEND", "RESUME", "FATAL" };
    log_info("evt: %s from %s (state=%s)", en[m->evt], usb_func_table[m->id]->name,
             state_name(M.state));

    switch ((usb_func_event_t)m->evt) {
        case UF_EVT_ENABLE:
            M.suspended = false;
            disarm_suspend_timer();
            M.host_up = true;
            if (M.state == ST_GREETER) {
                M.next_ask_ms = 0; /* 立刻问，不等节流 */
                try_ask();
            }
            /* ST_ASKING: 枚举抖动（reset 后重新 ENABLE），会话继续挂着
             * ST_SNOOZE: 用户这次插入已拒绝过，不再弹 */
            break;
        case UF_EVT_DISABLE:
            /* bus reset 也会发 DISABLE 且随后紧跟 ENABLE，不据此回退/撤弹窗 */
            M.suspended = false;
            disarm_suspend_timer();
            M.host_up = false;
            break;
        case UF_EVT_SUSPEND:
            M.suspended = true;
            arm_suspend_timer();
            break;
        case UF_EVT_RESUME:
            M.suspended = false;
            disarm_suspend_timer();
            break;
        case UF_EVT_FATAL:
            log_error("evt: FATAL from %s, back to greeter", usb_func_table[m->id]->name);
            switch_to(USB_FUNC_GREETER);
            break;
    }
}

static void on_suspend_timeout(void) {
    if (!M.suspended) return;
    log_info("suspend persisted %ums, treating as unplug (state=%s)",
             M.suspend_timeout_ms, state_name(M.state));
    M.host_up = false;
    switch (M.state) {
        case ST_ACTIVE:
            switch_to(USB_FUNC_GREETER);
            break;
        case ST_ASKING:
            /* 主机拔了，屏上的选择框撤掉；greeter 本来就绑着，等下次 ENABLE */
            end_ask(true);
            M.state = ST_GREETER;
            break;
        case ST_SNOOZE:
            /* 视为拔出：解除"本次插入不再弹窗"，下次插入重新询问 */
            M.state = ST_GREETER;
            break;
        default:
            break; /* GREETER 态无事可做 */
    }
    M.suspended = false;
}

/* ---- ctl 命令 ---- */
static void ctl_handler(void *ctx, const char *cmd, char *reply, size_t cap) {
    (void)ctx;
    log_info("ctl: '%s'", cmd);
    if (strcmp(cmd, "status") == 0) {
        const char *fn = M.current >= 0 ? usb_func_table[M.current]->name : "-";
        snprintf(reply, cap, "OK state=%s func=%s suspended=%d",
                 state_name(M.state), fn, M.suspended ? 1 : 0);
    } else if (strcmp(cmd, "greeter") == 0) {
        snprintf(reply, cap, switch_to(USB_FUNC_GREETER) == 0 ? "OK" : "ERR switch failed");
    } else if (strncmp(cmd, "select ", 7) == 0) {
        usb_func_id_t id;
        if (!usb_func_by_name(cmd + 7, &id)) {
            snprintf(reply, cap, "ERR unknown/uncompiled func '%s'", cmd + 7);
        } else {
            snprintf(reply, cap, switch_to(id) == 0 ? "OK" : "ERR switch failed");
        }
    } else if (strcmp(cmd, "none") == 0) {
        end_ask(true);
        stop_current();
        gadget_teardown_all();
        M.gadget_ready = false;
        M.state = ST_NONE;
        snprintf(reply, cap, "OK");
    } else if (strcmp(cmd, "resume") == 0) {
        snprintf(reply, cap, switch_to(USB_FUNC_GREETER) == 0 ? "OK" : "ERR switch failed");
    } else {
        snprintf(reply, cap, "ERR usage: status|greeter|select <func>|none|resume");
    }
}

/* ---- 主循环 ---- */
int manager_run(const manager_cfg_t *cfg) {
    M.suspend_timeout_ms = cfg->suspend_timeout_ms ? cfg->suspend_timeout_ms : 7000;

    if (pipe2(M.evt_pipe, O_CLOEXEC | O_NONBLOCK) != 0) return -1;
    M.timerfd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
    if (M.timerfd < 0) return -1;
    M.ctl_fd = ctl_sock_open();
    if (M.ctl_fd < 0) return -1;

    if (switch_to(USB_FUNC_GREETER) != 0) {
        log_error("manager: initial greeter failed");
        /* 不退出：留着 ctl 通道，可人工 resume 重试 */
    }

    while (!M.stop) {
        struct pollfd pfds[3] = {
            { .fd = M.evt_pipe[0], .events = POLLIN },
            { .fd = M.ctl_fd, .events = POLLIN },
            { .fd = M.timerfd, .events = POLLIN },
        };
        /* ASKING 态 200ms 轮询 UI 结果；其余 500ms 心跳 */
        int pr = poll(pfds, 3, M.state == ST_ASKING ? 200 : 500);
        if (pr < 0) {
            if (errno == EINTR) continue;
            log_error("manager: poll: %s", strerror(errno));
            break;
        }
        if (pfds[0].revents & POLLIN) {
            evt_msg_t m;
            while (read(M.evt_pipe[0], &m, sizeof(m)) == (ssize_t)sizeof(m))
                on_func_event(&m);
        }
        if (pfds[1].revents & POLLIN)
            ctl_sock_process(M.ctl_fd, ctl_handler, NULL);
        if (pfds[2].revents & POLLIN) {
            uint64_t exp;
            if (read(M.timerfd, &exp, sizeof(exp)) == sizeof(exp))
                on_suspend_timeout();
        }
        if (M.state == ST_ASKING) {
            on_ask_result();
        } else if (M.state == ST_GREETER && M.host_up) {
            /* drm 启动晚于插线（开机即插着）时的补问路径 */
            try_ask();
        }
    }

    log_info("manager: shutting down");
    end_ask(true);
    stop_current();
    gadget_teardown_all();
    ctl_sock_close(M.ctl_fd);
    close(M.timerfd);
    close(M.evt_pipe[0]);
    close(M.evt_pipe[1]);
    return 0;
}
