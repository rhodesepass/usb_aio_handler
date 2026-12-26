#include "manager.h"
#include "aio_log.h"
#include "ctl_sock.h"
#include "funcs/ble/ble_module.h"
#include "gadget.h"
#include "ui_ipc.h"
#include "usb_func.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#ifndef USB_MODE_DIR
#define USB_MODE_DIR "/root/.epass"
#endif
#ifndef QUICK_START_ACTIVE
#define QUICK_START_ACTIVE "/run/epass-quick-start"
#endif
#define USB_MODE_PATH USB_MODE_DIR "/epass_usb_mode"
#define USB_MODE_TEMP USB_MODE_PATH ".tmp"
#define USB_FRAME_SAMPLE_MS 250
#define USB_FRAME_MAX_GAP_MS 1000
#ifndef BMC_STATUS_PATH
#define BMC_STATUS_PATH "/sys/class/power_supply/epass-bmc/status"
#endif
/* BMC 和内核各约 2 秒轮询一次，避免把一次 BQ 读取失败当成拔线。 */
#define POWER_LOSS_CONFIRM_MS 4500
#define RETRY_MIN_MS 2000
#define RETRY_MAX_MS 30000
#ifndef DISPLAY_LOCK
#define DISPLAY_LOCK "/run/epass-usb-display.lock"
#endif

static const usb_func_id_t choice_func[] = {
    [UIX_USB_CHOICE_MTP] = USB_FUNC_MTP,
    [UIX_USB_CHOICE_EPASS] = USB_FUNC_EPASS,
    [UIX_USB_CHOICE_FIDO] = USB_FUNC_FIDO,
    [UIX_USB_CHOICE_CHARGE_ONLY] = USB_FUNC_GREETER,
    [UIX_USB_CHOICE_BLE] = USB_FUNC_BLE,
};

typedef struct {
    uint32_t gen;
    uint8_t id;
    uint8_t evt;
} evt_msg_t;

static struct {
    int current;         /* usb_func_id_t，-1 = 无 */
    uint32_t preferred;
    uint32_t gen;
    int evt_pipe[2];
    int ctl_fd;
    int timerfd;
    bool loss_pending;
    bool loss_expired;
    int64_t discharge_deadline_ms;
    bool gadget_ready;
    int64_t retry_at_ms;
    int retry_delay_ms;
    int display_fd;
    bool display;
    usb_func_id_t after_display;
    bool connected;
    bool ble_enabled;
    bool ble_failed;
    bool quick_start;
    int last_frame;
    int64_t frame_changed_ms;
    int64_t next_frame_ms;
    uint32_t suspend_timeout_ms;
    uf_event_sink_t sink;
    volatile int stop;
    bool ask_requested;
    bool ask_manual;
    ui_ipc_client_t ui;
    uint32_t ask_session;
    int64_t next_ask_ms; /* drm 未就绪/冲突时的重试节流 */
} M = { .current = -1, .last_frame = -1, .preferred = UIX_USB_CHOICE_COUNT,
        .evt_pipe = { -1, -1 }, .ctl_fd = -1, .timerfd = -1,
        .ui = { .fd = -1 } };

static const char *state_name(void) {
    if (M.display) return "DISPLAY";
    if (M.retry_at_ms) return "RETRYING";
    if (M.ask_session) return "ASKING";
    if (M.current < 0) return "NONE";
    return M.current == USB_FUNC_GREETER ? "GREETER" : "ACTIVE";
}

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

static void arm_loss_timer(void) {
    if (!M.connected || M.loss_pending) return;
    struct itimerspec its = { 0 };
    its.it_value.tv_sec = M.suspend_timeout_ms / 1000;
    its.it_value.tv_nsec = (M.suspend_timeout_ms % 1000) * 1000000L;
    timerfd_settime(M.timerfd, 0, &its, NULL);
    M.loss_pending = true;
}

static void disarm_loss_timer(void) {
    struct itimerspec its = { 0 };
    timerfd_settime(M.timerfd, 0, &its, NULL);
    M.loss_pending = false;
    M.loss_expired = false;
    M.discharge_deadline_ms = 0;
    M.last_frame = -1;
    M.next_frame_ms = 0;
}

/* ---- UIX 会话 ---- */
static void end_ask(bool cancel_remote) {
    if (M.ask_session) {
        if (cancel_remote)
            ui_ipc_session_cancel(&M.ui, M.ask_session);
        M.ask_session = 0;
    }
    ui_ipc_disconnect(&M.ui);
    M.ask_requested = false;
    M.ask_manual = false;
}

static bool choice_available(uint32_t choice) {
    if (choice == UIX_USB_CHOICE_BLE &&
        (!M.connected || (M.loss_pending && M.current != USB_FUNC_BLE) ||
         access(BMC_HCI_PATH, R_OK | W_OK) != 0))
        return false;
    return choice < UIX_USB_CHOICE_COUNT && usb_func_table[choice_func[choice]];
}

static const char *choice_name(uint32_t choice) {
    return choice == UIX_USB_CHOICE_CHARGE_ONLY ? "charge" : usb_func_table[choice_func[choice]]->name;
}

static void load_preference(void) {
    FILE *f = fopen(USB_MODE_PATH, "r");
    if (!f) {
        if (errno != ENOENT) log_error("usb mode: read: %s", strerror(errno));
        return;
    }
    char line[32];
    if (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        for (uint32_t choice = 0; choice < UIX_USB_CHOICE_COUNT; ++choice) {
            if (choice != UIX_USB_CHOICE_BLE && choice_available(choice) &&
                strcmp(line, choice_name(choice)) == 0) {
                M.preferred = choice;
                break;
            }
        }
    }
    fclose(f);
}

static void remember_choice(uint32_t choice) {
    /* PC 接管后手机不能连回本机，必须每次接线重新选择。 */
    if (choice == UIX_USB_CHOICE_BLE || M.preferred == choice) return;
    FILE *f = fopen(USB_MODE_TEMP, "w");
    if (!f) {
        log_error("usb mode: open: %s", strerror(errno));
        return;
    }
    bool saved = fprintf(f, "%s\n", choice_name(choice)) > 0 &&
                 fflush(f) == 0 && fsync(fileno(f)) == 0;
    if (fclose(f) != 0) saved = false;
    if (!saved || rename(USB_MODE_TEMP, USB_MODE_PATH) != 0) {
        log_error("usb mode: save: %s", strerror(errno));
        unlink(USB_MODE_TEMP);
        return;
    }
    M.preferred = choice;
    int dir = open(USB_MODE_DIR, O_DIRECTORY | O_CLOEXEC);
    if (dir < 0 || fsync(dir) != 0)
        log_error("usb mode: sync directory: %s", strerror(errno));
    if (dir >= 0) close(dir);
}

static uint32_t current_choice(void) {
    if (!M.connected) return M.preferred;
    if (M.current == USB_FUNC_GREETER)
        return M.preferred == UIX_USB_CHOICE_CHARGE_ONLY ? M.preferred : UIX_USB_CHOICE_COUNT;
    for (uint32_t choice = 0; choice < UIX_USB_CHOICE_COUNT; ++choice) {
        if (M.current == (int)choice_func[choice]) return choice;
    }
    return UIX_USB_CHOICE_COUNT;
}

static uint32_t usb_select_options(uint32_t current) {
    uint32_t options = M.ask_manual ? UIX_USB_SELECT_MANUAL : 0;
    if (M.connected) options |= UIX_USB_SELECT_CONNECTED;
    if (M.ble_failed) options |= UIX_USB_SELECT_BLE_FAILED;
    for (uint32_t choice = 0; choice < UIX_USB_CHOICE_COUNT; ++choice)
        if (choice_available(choice)) options |= 1u << choice;
    if (choice_available(current)) options |= 1u << (current + UIX_USB_CURRENT_SHIFT);
    return options;
}

static void try_ask(void) {
    if (M.quick_start || M.next_ask_ms > now_ms()) return;
    M.next_ask_ms = now_ms() + 2000;

    if (ui_ipc_connect(&M.ui) != 0) {
        log_debug("ask: drm_app_neo unreachable, retrying");
        return;
    }
    uint32_t current = current_choice();
    uint32_t timeout_ms = M.ask_manual || current == UIX_USB_CHOICE_COUNT ? 60000 : 30000;
    int rc = ui_ipc_usb_select_start(&M.ui, usb_select_options(current), timeout_ms, &M.ask_session);
    if (rc == 0) {
        M.ble_failed = false;
        log_info("ask: UI session %u started", M.ask_session);
    } else {
        /* -2 = 屏上已有别的弹窗，稍后重试；其他失败同样节流重试 */
        log_info("ask: start failed (%d)", rc);
        ui_ipc_disconnect(&M.ui);
    }
}

static int switch_to(usb_func_id_t id);

static int apply_choice(uint32_t choice) {
    usb_func_id_t id = choice_func[choice];
    return M.current == (int)id ? 0 : switch_to(id);
}

static void on_ask_result(void) {
    uint32_t state = UIX_PENDING, choice = 0;
    int rc = ui_ipc_session_poll(&M.ui, M.ask_session, &state, &choice);
    if (rc != 0) {
        log_info("ask: poll failed (%d)", rc);
        end_ask(false);
        return;
    }
    if (state == UIX_PENDING) return;

    end_ask(false); /* 终态已被取走，drm 侧会话已释放 */
    if (state == UIX_CONFIRMED && choice_available(choice) &&
        (!M.connected || apply_choice(choice) == 0))
        remember_choice(choice);
}

/* ---- 切换 ---- */
static void stop_current(void) {
    if (M.current < 0) return;
    if (M.loss_expired) {
        disarm_loss_timer();
        arm_loss_timer();
    }
    gadget_unbind_udc(); /* 先解绑：阻塞的 ep I/O 拿到 -ESHUTDOWN 才能收线程 */
    usb_func_table[M.current]->stop();
    M.current = -1;
    M.last_frame = -1;
    M.discharge_deadline_ms = 0;
}

static int switch_to(usb_func_id_t id) {
    const usb_func_ops_t *ops = usb_func_table[id];
    if (!ops) {
        log_error("switch: func %d not compiled in", id);
        return -1;
    }
    log_info("switch: -> %s", ops->name);
    stop_current();

    if (!M.gadget_ready) {
        if (gadget_init() != 0) goto retry;
        M.gadget_ready = true;
    }

    gadget_func_cfg_t cfg = {
        .ffs_instance = ops->ffs_instance,
        .ffs_mount = ops->ffs_mount,
        .product = ops->product,
        .id_product = ops->id_product,
        .os_desc = ops->needs_os_desc,
        .bluetooth = id == USB_FUNC_BLE,
    };
    if (id == USB_FUNC_GREETER && M.quick_start) {
        cfg.product = "ePass Quick Start";
        cfg.id_product = 0x0206;
    }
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
    M.ble_enabled = false;
    M.retry_at_ms = 0;
    M.retry_delay_ms = 0;
    log_info("switch: %s up", ops->name);
    return 0;

fail:
    log_error("switch: %s failed, teardown", ops->name);
    gadget_teardown_all();
    M.gadget_ready = false;
    if (id != USB_FUNC_GREETER) {
        log_info("switch: falling back to greeter");
        if (id == USB_FUNC_BLE) {
            M.ble_failed = true;
            M.connected = false;
        }
        switch_to(USB_FUNC_GREETER);
        return -1;
    }
retry:
    end_ask(true);
    disarm_loss_timer();
    M.connected = false;
    M.retry_delay_ms = M.retry_delay_ms ? M.retry_delay_ms * 2 : RETRY_MIN_MS;
    if (M.retry_delay_ms > RETRY_MAX_MS) M.retry_delay_ms = RETRY_MAX_MS;
    M.retry_at_ms = now_ms() + M.retry_delay_ms;
    log_error("switch: gadget unavailable, retry in %d ms", M.retry_delay_ms);
    return -1;
}

static void retry_greeter(int64_t now) {
    if (M.retry_at_ms && now >= M.retry_at_ms)
        switch_to(USB_FUNC_GREETER);
}

static int resume_greeter(void) {
    end_ask(true);
    M.connected = false;
    disarm_loss_timer();
    return switch_to(USB_FUNC_GREETER);
}

static void update_quick_start(void) {
    bool active = access(QUICK_START_ACTIVE, F_OK) == 0;
    if (M.quick_start == active) return;
    M.quick_start = active;
    if (M.current == USB_FUNC_GREETER) resume_greeter();
}

/* ---- 模块事件处理 ---- */
static void on_func_event(const evt_msg_t *m) {
    if (m->gen != M.gen || M.current != m->id) {
        log_debug("evt: stale (gen %u != %u), drop", m->gen, M.gen);
        return;
    }
    static const char *en[] = { "ENABLE", "DISABLE", "SUSPEND", "RESUME", "FATAL" };
    log_info("evt: %s from %s (state=%s)", en[m->evt], usb_func_table[m->id]->name,
             state_name());

    if (m->id == USB_FUNC_BLE && (m->evt == UF_EVT_DISABLE || m->evt == UF_EVT_FATAL)) {
        /* 断开后不能把已借出的控制器交给下一台主机。 */
        if (m->evt == UF_EVT_FATAL && !M.ble_enabled) M.ble_failed = true;
        resume_greeter();
        return;
    }
    switch ((usb_func_event_t)m->evt) {
        case UF_EVT_ENABLE:
            if (m->id == USB_FUNC_BLE) M.ble_enabled = true;
            disarm_loss_timer();
            /* 主动切换功能也会重新枚举，本次插入只询问一次。 */
            if (!M.connected) {
                M.connected = true;
                M.ask_requested = !M.quick_start;
                M.next_ask_ms = 0;
                if (!M.quick_start && M.current == USB_FUNC_GREETER && choice_available(M.preferred))
                    apply_choice(M.preferred);
            }
            break;
        case UF_EVT_DISABLE:
        case UF_EVT_SUSPEND:
            /* 总线重置和短挂起也会触发这些事件，等重新 ENABLE / RESUME。 */
            arm_loss_timer();
            break;
        case UF_EVT_RESUME:
            disarm_loss_timer();
            break;
        case UF_EVT_FATAL:
            log_error("evt: FATAL from %s, back to greeter", usb_func_table[m->id]->name);
            switch_to(USB_FUNC_GREETER);
            break;
    }
}

static void link_lost(void) {
    disarm_loss_timer();
    M.connected = false;
    if (!M.ask_manual) end_ask(true);
    if (M.current != USB_FUNC_GREETER) switch_to(USB_FUNC_GREETER);
}

static bool needs_power_confirmation(void) {
    /* HID 和 btusb 空闲时都可能选择性挂起并停止发送帧。 */
    return M.current == USB_FUNC_FIDO || M.current == USB_FUNC_BLE;
}

static void on_loss_timeout(void) {
    if (!M.loss_pending) return;
    if (needs_power_confirmation()) {
        M.loss_expired = true;
        return;
    }
    log_info("bus inactive for %ums, treating as unplug", M.suspend_timeout_ms);
    link_lost();
}

static bool bmc_discharging(void) {
    char status[32];
    FILE *f = fopen(BMC_STATUS_PATH, "r");
    if (!f) return false;
    bool discharging = fgets(status, sizeof(status), f) &&
                       strcmp(status, "Discharging\n") == 0;
    fclose(f);
    return discharging;
}

static void check_bus_frames(int64_t now) {
    if (!M.connected || M.current < 0 || now < M.next_frame_ms) return;
    int frame = gadget_frame_number();
    bool gap = now - M.next_frame_ms >= USB_FRAME_MAX_GAP_MS;
    if (gap) M.discharge_deadline_ms = 0;
    if (frame != M.last_frame || gap) {
        M.last_frame = frame;
        M.frame_changed_ms = now;
    }
    M.next_frame_ms = now + USB_FRAME_SAMPLE_MS;
    /* MUSB can leave the gadget configured until the host resets it on replug. */
    bool stalled = frame >= 0 && now - M.frame_changed_ms >= M.suspend_timeout_ms;
    if (needs_power_confirmation()) {
        /* 外电仍在或状态未知时，保留端点并继续复查。 */
        if ((!M.loss_expired && !stalled) || !bmc_discharging()) {
            M.discharge_deadline_ms = 0;
            return;
        }
        if (!M.discharge_deadline_ms)
            M.discharge_deadline_ms = now + POWER_LOSS_CONFIRM_MS;
        if (now < M.discharge_deadline_ms) return;
        log_info("%s bus inactive and external power lost, treating as unplug",
                 usb_func_table[M.current]->name);
    } else {
        if (!stalled) return;
        log_info("USB frame number stalled for %ums, treating as unplug", M.suspend_timeout_ms);
    }
    link_lost();
}

static bool display_locked(void) {
    if (flock(M.display_fd, LOCK_EX | LOCK_NB) == 0) {
        flock(M.display_fd, LOCK_UN);
        return false;
    }
    return errno == EWOULDBLOCK;
}

static void reclaim_display(void) {
    if (!M.display || flock(M.display_fd, LOCK_EX | LOCK_NB) != 0) return;
    /* 清残留期间阻止下一次副屏启动，避免误拆新会话。 */
    if (gadget_cleanup_display() == 0) {
        M.display = false;
        switch_to(M.after_display);
    }
    flock(M.display_fd, LOCK_UN);
}

/* ---- ctl 命令 ---- */
static void ctl_handler(void *ctx, const char *cmd, char *reply, size_t cap) {
    (void)ctx;
    if (strcmp(cmd, "status") != 0) log_info("ctl: '%s'", cmd);
    if (strcmp(cmd, "status") == 0) {
        const char *fn = M.current >= 0 ? usb_func_table[M.current]->name : "-";
        snprintf(reply, cap, "OK state=%s func=%s suspended=%d preferred=%s",
                 state_name(), fn, M.loss_pending ? 1 : 0,
                 choice_available(M.preferred) ? choice_name(M.preferred) : "-");
    } else if (M.display) {
        snprintf(reply, cap, "ERR display busy");
    } else if (strcmp(cmd, "menu") == 0) {
        if (M.retry_at_ms) switch_to(USB_FUNC_GREETER);
        if (M.current < 0) {
            snprintf(reply, cap, "ERR gadget unavailable");
            return;
        }
        M.ask_requested = true;
        M.ask_manual = true;
        M.next_ask_ms = 0;
        snprintf(reply, cap, "OK");
    } else if (strcmp(cmd, "greeter") == 0 || strcmp(cmd, "resume") == 0) {
        snprintf(reply, cap, resume_greeter() == 0 ? "OK" : "ERR switch failed");
    } else if (strncmp(cmd, "select ", 7) == 0) {
        usb_func_id_t id;
        if (!usb_func_by_name(cmd + 7, &id)) {
            snprintf(reply, cap, "ERR unknown/uncompiled func '%s'", cmd + 7);
        } else if (id == USB_FUNC_BLE && !choice_available(UIX_USB_CHOICE_BLE)) {
            snprintf(reply, cap, "ERR BLE requires a USB host and BMC HCI");
        } else {
            end_ask(true);
            snprintf(reply, cap, switch_to(id) == 0 ? "OK" : "ERR switch failed");
        }
    } else if (strcmp(cmd, "none") == 0 || strcmp(cmd, "display") == 0) {
        if (strcmp(cmd, "display") == 0) {
            if ((M.current < 0 && !M.retry_at_ms) || !display_locked()) {
                snprintf(reply, cap, "ERR display unavailable");
                return;
            }
            M.after_display = M.current < 0 || M.current == USB_FUNC_BLE
                              ? USB_FUNC_GREETER : (usb_func_id_t)M.current;
            M.display = true;
        }
        /* 外接串口在 Host 模式下独占控制器，直到显式 resume/select。 */
        M.retry_at_ms = 0;
        M.retry_delay_ms = 0;
        end_ask(true);
        stop_current();
        gadget_teardown_all();
        M.gadget_ready = false;
        M.connected = false;
        disarm_loss_timer();
        snprintf(reply, cap, "OK");
    } else {
        snprintf(reply, cap, "ERR usage: status|menu|greeter|select <func>|display|none|resume");
    }
}

/* ---- 主循环 ---- */
int manager_run(const manager_cfg_t *cfg) {
    M.suspend_timeout_ms = cfg->suspend_timeout_ms ? cfg->suspend_timeout_ms : 7000;
    load_preference();

    if (pipe2(M.evt_pipe, O_CLOEXEC | O_NONBLOCK) != 0) return -1;
    M.timerfd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    if (M.timerfd < 0) return -1;
    M.display_fd = open(DISPLAY_LOCK, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (M.display_fd < 0) return -1;
    M.ctl_fd = ctl_sock_open();
    if (M.ctl_fd < 0) return -1;

    update_quick_start();
    /* 服务重启时，副屏可能仍在运行，也可能只留下未解绑的 gadget。 */
    M.display = true;
    M.after_display = USB_FUNC_GREETER;
    reclaim_display();

    while (!M.stop) {
        struct pollfd pfds[3] = {
            { .fd = M.evt_pipe[0], .events = POLLIN },
            { .fd = M.ctl_fd, .events = POLLIN },
            { .fd = M.timerfd, .events = POLLIN },
        };
        /* ASKING 态 200ms 轮询 UI 结果；其余 500ms 心跳 */
        int pr = poll(pfds, 3, M.ask_session ? 200 : 500);
        if (pr < 0) {
            if (errno == EINTR) continue;
            log_error("manager: poll: %s", strerror(errno));
            break;
        }
        update_quick_start();
        if (pfds[0].revents & POLLIN) {
            evt_msg_t m;
            while (read(M.evt_pipe[0], &m, sizeof(m)) == (ssize_t)sizeof(m))
                on_func_event(&m);
        }
        reclaim_display();
        if (pfds[1].revents & POLLIN)
            ctl_sock_process(M.ctl_fd, ctl_handler, NULL);
        if (pfds[2].revents & POLLIN) {
            uint64_t exp;
            if (read(M.timerfd, &exp, sizeof(exp)) == sizeof(exp))
                on_loss_timeout();
        }
        retry_greeter(now_ms());
        check_bus_frames(now_ms());
        if (M.ask_session) {
            on_ask_result();
        } else if (M.ask_requested && (M.ask_manual || !M.loss_pending)) {
            try_ask();
        }
    }

    log_info("manager: shutting down");
    end_ask(true);
    stop_current();
    gadget_teardown_all();
    ctl_sock_close(M.ctl_fd);
    close(M.display_fd);
    close(M.timerfd);
    close(M.evt_pipe[0]);
    close(M.evt_pipe[1]);
    return 0;
}
