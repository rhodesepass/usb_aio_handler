#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#define USB_MODE_DIR "."
#define QUICK_START_ACTIVE "quick-start"
#define DISPLAY_LOCK "display.lock"
#define BMC_STATUS_PATH "battery-status"
#define USB_PLUGIN_LOCK "plugin.lock"
#include <sys/socket.h>
#include "../src/manager.c"

static int bind_count;
static bool fail_bind;
static bool fail_init;
static bool cleanup_busy;
static int cleanups;
static int cancel_count;
static uint32_t menu_options;
static uint32_t menu_timeout;
static uint32_t result_state;
static uint32_t result_choice;
static bool fail_mtp;
static int frame_number = -1;
static gadget_func_cfg_t prepared;

static int func_start(uf_event_sink_t *sink) { (void)sink; return 0; }
static void func_stop(void) {}

static const usb_func_ops_t funcs[] = {
    [USB_FUNC_GREETER] = { .name = "greeter", .id_product = 0x0205,
                           .start = func_start, .stop = func_stop },
    [USB_FUNC_MTP] = { .name = "mtp", .ffs_instance = "mtp", .start = func_start, .stop = func_stop },
    [USB_FUNC_EPASS] = { .name = "epass", .start = func_start, .stop = func_stop },
    [USB_FUNC_FIDO] = { .name = "fido", .start = func_start, .stop = func_stop },
};
const usb_func_ops_t *usb_func_table[USB_FUNC_COUNT] = {
    &funcs[USB_FUNC_GREETER], &funcs[USB_FUNC_MTP], &funcs[USB_FUNC_EPASS], &funcs[USB_FUNC_FIDO],
};

const usb_func_ops_t *usb_func_by_name(const char *name, usb_func_id_t *id) {
    for (int i = 0; i < USB_FUNC_COUNT; ++i) {
        if (strcmp(funcs[i].name, name) == 0) {
            if (id) *id = (usb_func_id_t)i;
            return &funcs[i];
        }
    }
    return NULL;
}

int gadget_init(void) { return fail_init ? -1 : 0; }
int gadget_prepare(const gadget_func_cfg_t *cfg) {
    prepared = *cfg;
    return fail_mtp && cfg->ffs_instance && strcmp(cfg->ffs_instance, "mtp") == 0 ? -1 : 0;
}
int gadget_bind_udc(void) { ++bind_count; return fail_bind ? -1 : 0; }
int gadget_frame_number(void) { return frame_number; }
void gadget_unbind_udc(void) {}
void gadget_teardown_all(void) {}
int gadget_cleanup_display(void) { ++cleanups; return cleanup_busy ? -1 : 0; }

int ui_ipc_connect(ui_ipc_client_t *ui) { (void)ui; return 0; }
void ui_ipc_disconnect(ui_ipc_client_t *ui) { (void)ui; }
int ui_ipc_usb_select_start(ui_ipc_client_t *ui, uint32_t options, uint32_t timeout,
                            uint32_t *session) {
    (void)ui;
    menu_options = options;
    menu_timeout = timeout;
    *session = 1;
    return 0;
}
int ui_ipc_session_poll(ui_ipc_client_t *ui, uint32_t session, uint32_t *state, uint32_t *choice) {
    (void)ui;
    assert(session == 1);
    *state = result_state;
    *choice = result_choice;
    return 0;
}
int ui_ipc_session_cancel(ui_ipc_client_t *ui, uint32_t session) {
    (void)ui;
    assert(session == 1);
    ++cancel_count;
    return 0;
}

static void bus(usb_func_event_t evt) {
    evt_msg_t msg = { .gen = M.gen, .id = (uint8_t)M.current, .evt = evt };
    on_func_event(&msg);
}

static void answer(uint32_t state, uint32_t choice) {
    result_state = state;
    result_choice = choice;
    on_ask_result();
    assert(!M.ask_requested && !M.ask_session);
}

static void open_manual_menu(void) {
    char reply[64];
    ctl_handler(-1, "menu", reply, sizeof(reply));
    assert(strcmp(reply, "OK") == 0 && M.ask_manual);
    try_ask();
    assert(menu_options & UIX_USB_SELECT_MANUAL);
    assert(!!(menu_options & UIX_USB_SELECT_CONNECTED) == M.connected);
}

static uint32_t mode_bit(uint32_t choice) {
    return 1u << (UIX_USB_CURRENT_SHIFT + choice);
}

static void check_recovery(void) {
    char reply[128];
    fail_bind = true;
    assert(switch_to(USB_FUNC_GREETER) != 0);
    ctl_handler(-1, "status", reply, sizeof(reply));
    assert(strstr(reply, "state=RETRYING func=-"));
    fail_bind = false;
    open_manual_menu();
    assert(M.current == USB_FUNC_GREETER);
    answer(UIX_DENIED, 0);

    bus(UF_EVT_ENABLE);
    bus(UF_EVT_SUSPEND);
    fail_bind = true;
    assert(switch_to(USB_FUNC_MTP) != 0);
    assert(!M.connected && !M.loss_pending && !M.ask_requested && M.current < 0);
    int before = bind_count;
    retry_greeter(M.retry_at_ms - 1);
    assert(bind_count == before && M.retry_delay_ms == 2000);
    for (int i = 0; i < 5; ++i) retry_greeter(M.retry_at_ms);
    assert(bind_count == before + 5 && M.retry_delay_ms == 30000);
    fail_bind = false;
    retry_greeter(M.retry_at_ms);
    assert(M.current == USB_FUNC_GREETER && !M.retry_at_ms && !M.retry_delay_ms);

    ctl_handler(-1, "none", reply, sizeof(reply));
    fail_init = true;
    ctl_handler(-1, "resume", reply, sizeof(reply));
    assert(M.retry_at_ms && M.retry_delay_ms == 2000);
    ctl_handler(-1, "menu", reply, sizeof(reply));
    assert(strcmp(reply, "ERR gadget unavailable") == 0);
    ctl_handler(-1, "none", reply, sizeof(reply));
    fail_init = false;
    retry_greeter(INT64_MAX);
    ctl_handler(-1, "menu", reply, sizeof(reply));
    assert(strcmp(reply, "ERR gadget unavailable") == 0 && M.current < 0);
    assert(strcmp(state_name(), "NONE") == 0);
    ctl_handler(-1, "resume", reply, sizeof(reply));
    assert(strcmp(reply, "OK") == 0 && M.current == USB_FUNC_GREETER);
}

static void check_display(void) {
    char reply[128];
    M.display_fd = open(DISPLAY_LOCK, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    assert(M.display_fd >= 0);
    assert(switch_to(USB_FUNC_EPASS) == 0);
    ctl_handler(-1, "display", reply, sizeof(reply));
    assert(strncmp(reply, "ERR", 3) == 0 && M.current == USB_FUNC_EPASS);

    int ready[2];
    assert(pipe(ready) == 0);
    pid_t owner = fork();
    assert(owner >= 0);
    if (!owner) {
        close(ready[0]);
        int fd = open(DISPLAY_LOCK, O_RDWR);
        assert(fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) == 0);
        assert(write(ready[1], "x", 1) == 1);
        for (;;) pause();
    }
    close(ready[1]);
    assert(read(ready[0], reply, 1) == 1);
    close(ready[0]);
    ctl_handler(-1, "display", reply, sizeof(reply));
    assert(strcmp(reply, "OK") == 0 && M.current < 0);
    for (int i = 0; i < 10; ++i) reclaim_display();
    ctl_handler(-1, "resume", reply, sizeof(reply));
    assert(strncmp(reply, "ERR", 3) == 0 && cleanups == 0);
    assert(strcmp(state_name(), "DISPLAY") == 0);
    assert(kill(owner, SIGKILL) == 0 && waitpid(owner, NULL, 0) == owner);
    cleanup_busy = true;
    reclaim_display();
    assert(M.display && M.current < 0);
    cleanup_busy = false;
    reclaim_display();
    assert(!M.display && M.current == USB_FUNC_EPASS && cleanups == 2);
    assert(resume_greeter() == 0);
    close(M.display_fd);
    assert(unlink(DISPLAY_LOCK) == 0);
}

static void check_quick_start(void) {
    int fd = open(QUICK_START_ACTIVE, O_CREAT | O_WRONLY, 0600);
    assert(fd >= 0 && close(fd) == 0);
    update_quick_start();
    assert(switch_to(USB_FUNC_GREETER) == 0);
    assert(prepared.id_product == 0x0206 && strcmp(prepared.product, "ePass Quick Start") == 0);

    bus(UF_EVT_ENABLE);
    assert(M.connected && !M.ask_requested && M.current == USB_FUNC_GREETER);
    bus(UF_EVT_DISABLE);
    on_loss_timeout();
    bus(UF_EVT_ENABLE);
    assert(M.connected && !M.ask_requested && M.current == USB_FUNC_GREETER);
    assert(prepared.id_product == 0x0206);

    assert(unlink(QUICK_START_ACTIVE) == 0);
    update_quick_start();
    assert(!M.connected && !M.ask_requested && prepared.id_product == 0x0205);
    bus(UF_EVT_ENABLE);
    assert(M.connected && M.ask_requested && M.current == USB_FUNC_EPASS);
    try_ask();
    assert(menu_options & mode_bit(UIX_USB_CHOICE_EPASS));
    answer(UIX_DENIED, 0);
    assert(M.preferred == UIX_USB_CHOICE_EPASS);
    assert(resume_greeter() == 0);
}

static void power_status(const char *status) {
    FILE *f = fopen(BMC_STATUS_PATH, "w");
    assert(f && fprintf(f, "%s\n", status) > 0 && fclose(f) == 0);
}

static void check_fido_unplug(void) {
    M.preferred = UIX_USB_CHOICE_FIDO;
    bus(UF_EVT_ENABLE);
    bus(UF_EVT_ENABLE);
    assert(M.current == USB_FUNC_FIDO);
    int before = bind_count;
    int64_t now = 0;
    frame_number = 42;
    bus(UF_EVT_SUSPEND);
    on_loss_timeout();
    const char *powered[] = { "Full", "Charging", "Not charging", "Unknown", NULL };
    for (size_t i = 0; i < sizeof(powered) / sizeof(powered[0]); ++i) {
        if (powered[i]) power_status(powered[i]);
        else assert(unlink(BMC_STATUS_PATH) == 0);
        for (int j = 0; j < 16; ++j) check_bus_frames(now += 500);
        assert(M.connected && bind_count == before && !M.discharge_deadline_ms);
    }
    power_status("Discharging");
    for (int i = 0; i < 9; ++i) check_bus_frames(now += 500);
    assert(M.connected && M.discharge_deadline_ms);
    power_status("Full");
    check_bus_frames(now += 500);
    assert(!M.discharge_deadline_ms && M.connected);
    bus(UF_EVT_RESUME);
    assert(!M.loss_pending && !M.loss_expired);

    /* 没有 FunctionFS 事件时只靠停帧发现拔线。 */
    for (int i = 0; i < 16; ++i) check_bus_frames(now += 500);
    assert(M.connected && bind_count == before);
    power_status("Discharging");
    check_bus_frames(now += 500);
    assert(M.discharge_deadline_ms);
    ++frame_number;
    check_bus_frames(now += 500);
    assert(!M.discharge_deadline_ms);
    for (int i = 0; i < 12; ++i) check_bus_frames(now += 500);
    assert(M.connected && M.discharge_deadline_ms);
    check_bus_frames(now += 500);
    assert(!M.connected && M.current == USB_FUNC_GREETER && bind_count == before + 1);

    bus(UF_EVT_ENABLE);
    bus(UF_EVT_ENABLE);
    assert(M.current == USB_FUNC_FIDO && bind_count == before + 2);
    frame_number = -1;
    bus(UF_EVT_DISABLE);
    on_loss_timeout();
    check_bus_frames(now += 500);
    assert(M.discharge_deadline_ms);
    bus(UF_EVT_ENABLE);
    assert(!M.discharge_deadline_ms && !M.loss_pending);
    bus(UF_EVT_SUSPEND);
    on_loss_timeout();
    check_bus_frames(now += 500);
    assert(M.discharge_deadline_ms);
    check_bus_frames(now += 5000);
    assert(M.connected && M.discharge_deadline_ms > now);
    assert(switch_to(USB_FUNC_EPASS) == 0);
    assert(M.loss_pending && !M.loss_expired && !M.discharge_deadline_ms);
    bus(UF_EVT_ENABLE);
    assert(!M.loss_pending && M.connected);
    assert(switch_to(USB_FUNC_FIDO) == 0);
    bus(UF_EVT_ENABLE);
    bus(UF_EVT_SUSPEND);
    on_loss_timeout();
    for (int i = 0; i < 10; ++i) check_bus_frames(now += 500);
    assert(!M.connected && M.current == USB_FUNC_GREETER);
    assert(unlink(BMC_STATUS_PATH) == 0);
}

static int start_plugin(const char *name, int *lock) {
    int ctl[2];
    char cmd[64], reply[128];
    *lock = open(USB_PLUGIN_LOCK, O_RDWR);
    assert(*lock >= 0 && !flock(*lock, LOCK_EX | LOCK_NB));
    assert(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, ctl));
    snprintf(cmd, sizeof(cmd), "acquire %s", name);
    ctl_handler(ctl[0], cmd, reply, sizeof(reply));
    close(ctl[0]);
    assert(!strcmp(reply, "OK"));
    assert(M.current == -1 && M.connected && !strcmp(M.plugin, name));
    assert(!M.gadget_ready && !M.loss_pending && !M.handoff_until);
    return ctl[1];
}

static void expect_stop(int ctl) {
    char msg[16];
    assert(recv(ctl, msg, sizeof(msg), MSG_DONTWAIT) == 4 && !memcmp(msg, "stop", 4));
}

static void check_plugins(void) {
    char reply[128];
    fail_mtp = false;
    assert(M.current == USB_FUNC_EPASS && M.preferred == UIX_USB_CHOICE_EPASS);
    M.plugin_lock = open(USB_PLUGIN_LOCK, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    assert(M.plugin_lock >= 0);
    ctl_handler(-1, "select ble", reply, sizeof(reply));
    assert(!strncmp(reply, "ERR", 3) && M.current == USB_FUNC_EPASS);
    ctl_handler(-1, "acquire ble", reply, sizeof(reply));
    assert(!strncmp(reply, "ERR", 3) && M.current == USB_FUNC_EPASS);
    const char *invalid[] = { "", "0usb", "AB", "bad id", "epass", "mtp", "fido",
                              "greeter", "charge", "none", "../file", "a1234567890123456789012345678901" };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
        assert(!plugin_id_valid(invalid[i]));
    assert(plugin_id_valid("a_1-b") && plugin_id_valid("a123456789012345678901234567890"));
    int lock;
    int ctl = start_plugin("ble", &lock);
    int before = bind_count;
    ctl_handler(-1, "status", reply, sizeof(reply));
    assert(strstr(reply, "func=ble suspended=0 preferred=epass plugin=1"));
    ctl_handler(-1, "acquire display", reply, sizeof(reply));
    assert(!strncmp(reply, "ERR", 3));
    ctl_handler(-1, "display", reply, sizeof(reply));
    assert(!strncmp(reply, "ERR", 3));
    open_manual_menu();
    assert(menu_options == (15 | UIX_USB_SELECT_MANUAL | UIX_USB_SELECT_PLUGINS |
                            UIX_USB_SELECT_CONNECTED));
    answer(UIX_CONFIRMED, UIX_USB_CHOICE_MTP);
    expect_stop(ctl);
    reclaim_plugin();
    assert(bind_count == before && M.preferred == UIX_USB_CHOICE_EPASS);
    close(ctl);
    close(lock);
    reclaim_plugin();
    assert(M.current == USB_FUNC_MTP && M.preferred == UIX_USB_CHOICE_MTP);
    bus(UF_EVT_ENABLE);

    ctl = start_plugin("ble", &lock);
    open_manual_menu();
    before = bind_count;
    int cancels = cancel_count;
    ctl_handler(-1, "release", reply, sizeof(reply));
    assert(!strcmp(reply, "OK"));
    expect_stop(ctl);
    close(ctl);
    close(lock);
    reclaim_plugin();
    assert(M.handoff_until && M.ask_session && cancel_count == cancels && bind_count == before);
    ctl_handler(-1, "status", reply, sizeof(reply));
    assert(strstr(reply, "state=HANDOFF") && strstr(reply, "plugin=0"));
    ctl = start_plugin("display", &lock);
    answer(UIX_CANCELLED, 0);
    close(ctl); /* usbaioctl exits before the foreground renderer. */
    plugin_message();
    assert(M.plugin_ctl == -1);
    reclaim_plugin();
    assert(bind_count == before && !strcmp(M.plugin, "display"));
    M.plugin[0] = '\0';
    recover_owner(); /* Restart while the renderer still owns its lock. */
    assert(!strcmp(M.plugin, "display") && bind_count == before);
    close(lock);
    cleanup_busy = true;
    reclaim_plugin();
    assert(bind_count == before);
    cleanup_busy = false;
    reclaim_plugin();
    assert(M.current == USB_FUNC_GREETER && !M.connected && !M.plugin[0]);
    bus(UF_EVT_ENABLE);
    assert(M.current == USB_FUNC_MTP);
    for (int i = 0; i < 2; ++i) {
        ctl = start_plugin(i ? "other" : "ble", &lock);
        assert(write(ctl, "failed", 6) == 6);
        close(ctl);
        close(lock);
        reclaim_plugin();
        bus(UF_EVT_ENABLE);
        try_ask();
        assert(menu_options & (i ? UIX_USB_SELECT_PLUGIN_FAILED : UIX_USB_SELECT_BLE_FAILED));
        answer(UIX_DENIED, 0);
        assert(!M.plugin_failure && M.current == USB_FUNC_MTP);
    }
    ctl = start_plugin("ble", &lock);
    ctl_handler(-1, "select epass", reply, sizeof(reply));
    assert(!strcmp(reply, "OK"));
    expect_stop(ctl);
    close(ctl);
    close(lock);
    reclaim_plugin();
    assert(M.current == USB_FUNC_EPASS && M.preferred == UIX_USB_CHOICE_MTP);
    close(M.plugin_lock);
    assert(!unlink(USB_PLUGIN_LOCK));
    FILE *f = fopen(USB_MODE_PATH, "w");
    assert(f && fprintf(f, "ble\n") > 0 && !fclose(f));
    M.preferred = UIX_USB_CHOICE_COUNT;
    load_preference();
    assert(M.preferred == UIX_USB_CHOICE_COUNT);
}

int main(void) {
    char workdir[] = "/tmp/epass-usb-mode-test.XXXXXX";
    assert(mkdtemp(workdir) && chdir(workdir) == 0);
    M.timerfd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    assert(M.timerfd >= 0);
    M.suspend_timeout_ms = 2000;
    check_recovery();
    check_display();
    M.preferred = UIX_USB_CHOICE_EPASS;
    check_quick_start();
    check_fido_unplug();
    M.preferred = UIX_USB_CHOICE_COUNT;
    load_preference();
    assert(M.preferred == UIX_USB_CHOICE_COUNT);
    assert(switch_to(USB_FUNC_GREETER) == 0);

    bus(UF_EVT_ENABLE);
    assert(M.ask_requested && M.current == USB_FUNC_GREETER);
    try_ask();
    assert(menu_options == (15 | UIX_USB_SELECT_PLUGINS | UIX_USB_SELECT_CONNECTED) && menu_timeout == 60000);
    answer(UIX_CONFIRMED, UIX_USB_CHOICE_EPASS);
    assert(M.current == USB_FUNC_EPASS && M.preferred == UIX_USB_CHOICE_EPASS);
    M.preferred = UIX_USB_CHOICE_COUNT;
    load_preference();
    assert(M.preferred == UIX_USB_CHOICE_EPASS);
    bus(UF_EVT_ENABLE);
    assert(!M.ask_requested);

    bus(UF_EVT_DISABLE);
    assert(M.loss_pending);
    bus(UF_EVT_ENABLE);
    assert(!M.loss_pending && !M.ask_requested);
    bus(UF_EVT_SUSPEND);
    bus(UF_EVT_RESUME);
    assert(!M.loss_pending && !M.ask_requested);

    bus(UF_EVT_DISABLE);
    on_loss_timeout();
    assert(!M.connected && M.current == USB_FUNC_GREETER);
    bus(UF_EVT_ENABLE);
    assert(M.ask_requested && M.current == USB_FUNC_EPASS);
    try_ask();
    assert(menu_options == (15 | UIX_USB_SELECT_PLUGINS | UIX_USB_SELECT_CONNECTED | mode_bit(UIX_USB_CHOICE_EPASS)) &&
           menu_timeout == 30000);
    int before = bind_count;
    answer(UIX_TIMEOUT, 0);
    assert(bind_count == before && M.current == USB_FUNC_EPASS);

    open_manual_menu();
    assert(bind_count == before);
    answer(UIX_CONFIRMED, UIX_USB_CHOICE_EPASS);
    assert(bind_count == before);
    bus(UF_EVT_SUSPEND);
    on_loss_timeout();
    assert(!M.connected && M.current == USB_FUNC_GREETER);
    open_manual_menu();
    before = bind_count;
    answer(UIX_CONFIRMED, UIX_USB_CHOICE_CHARGE_ONLY);
    assert(bind_count == before && M.preferred == UIX_USB_CHOICE_CHARGE_ONLY);
    bus(UF_EVT_ENABLE);
    try_ask();
    assert(menu_options == (15 | UIX_USB_SELECT_PLUGINS | UIX_USB_SELECT_CONNECTED | mode_bit(UIX_USB_CHOICE_CHARGE_ONLY)));
    bus(UF_EVT_DISABLE);
    on_loss_timeout();
    assert(cancel_count == 1 && !M.connected && !M.ask_session);

    bus(UF_EVT_ENABLE);
    try_ask();
    fail_mtp = true;
    answer(UIX_CONFIRMED, UIX_USB_CHOICE_MTP);
    assert(M.current == USB_FUNC_GREETER && M.preferred == UIX_USB_CHOICE_CHARGE_ONLY);

    open_manual_menu();
    bus(UF_EVT_DISABLE);
    answer(UIX_CONFIRMED, UIX_USB_CHOICE_EPASS);
    assert(M.loss_pending);
    on_loss_timeout();
    assert(!M.connected && M.current == USB_FUNC_GREETER && M.preferred == UIX_USB_CHOICE_EPASS);

    bus(UF_EVT_ENABLE);
    try_ask();
    answer(UIX_DENIED, 0);
    for (int ms = 500; ms <= 2500; ms += 500) check_bus_frames(ms);
    assert(M.connected && !M.ask_requested);

    frame_number = 2047;
    check_bus_frames(3000);
    frame_number = 0;
    check_bus_frames(3500);
    bus(UF_EVT_DISABLE);
    bus(UF_EVT_ENABLE);
    check_bus_frames(4000);
    frame_number = 499;
    check_bus_frames(4500);
    assert(M.connected && !M.ask_requested);

    check_bus_frames(7000);
    assert(M.connected);
    for (int ms = 7500; ms < 9000; ms += 500) check_bus_frames(ms);
    assert(M.connected);
    check_bus_frames(9000);
    assert(!M.connected && M.current == USB_FUNC_GREETER);
    bus(UF_EVT_ENABLE);
    assert(M.connected && M.ask_requested && M.current == USB_FUNC_EPASS);
    check_plugins();
    assert(unlink(USB_MODE_PATH) == 0 && chdir("/") == 0 && rmdir(workdir) == 0);
    close(M.timerfd);
    puts("PASS: USB mode persistence, BLE takeover, suspend and unplug, reconnect, debounce, menu, fallback and display recovery");
    return 0;
}
