#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define USB_MODE_DIR "."
#include "../src/manager.c"

static int bind_count;
static int cancel_count;
static uint32_t menu_options;
static uint32_t menu_timeout;
static uint32_t result_state;
static uint32_t result_choice;
static bool fail_mtp;
static int frame_number = -1;

static int func_start(uf_event_sink_t *sink) { (void)sink; return 0; }
static void func_stop(void) {}

static const usb_func_ops_t funcs[] = {
    [USB_FUNC_GREETER] = { .name = "greeter", .start = func_start, .stop = func_stop },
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
            *id = (usb_func_id_t)i;
            return &funcs[i];
        }
    }
    return NULL;
}

int gadget_init(void) { return 0; }
int gadget_prepare(const gadget_func_cfg_t *cfg) {
    return fail_mtp && cfg->ffs_instance && strcmp(cfg->ffs_instance, "mtp") == 0 ? -1 : 0;
}
int gadget_bind_udc(void) { ++bind_count; return 0; }
int gadget_frame_number(void) { return frame_number; }
void gadget_unbind_udc(void) {}
void gadget_teardown_all(void) {}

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
    ctl_handler(NULL, "menu", reply, sizeof(reply));
    assert(strcmp(reply, "OK") == 0 && M.ask_manual);
    try_ask();
    assert(menu_options & UIX_USB_SELECT_MANUAL);
}

static uint32_t mode_bit(uint32_t choice) {
    return 1u << (UIX_USB_CURRENT_SHIFT + choice);
}

int main(void) {
    char workdir[] = "/tmp/epass-usb-mode-test.XXXXXX";
    assert(mkdtemp(workdir) && chdir(workdir) == 0);
    M.timerfd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    assert(M.timerfd >= 0);
    M.suspend_timeout_ms = 2000;
    load_preference();
    assert(M.preferred == UIX_USB_CHOICE_COUNT);
    assert(switch_to(USB_FUNC_GREETER) == 0);

    bus(UF_EVT_ENABLE);
    assert(M.ask_requested && M.current == USB_FUNC_GREETER);
    try_ask();
    assert(menu_options == 15 && menu_timeout == 60000);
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
    assert(menu_options == (15 | mode_bit(UIX_USB_CHOICE_EPASS)) && menu_timeout == 30000);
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
    assert(menu_options == (15 | mode_bit(UIX_USB_CHOICE_CHARGE_ONLY)));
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
    assert(unlink(USB_MODE_PATH) == 0 && chdir("/") == 0 && rmdir(workdir) == 0);
    close(M.timerfd);
    puts("PASS: USB mode persistence, reconnect, debounce, manual menu and fallback");
    return 0;
}
