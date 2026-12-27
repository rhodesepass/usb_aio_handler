/* Real manager loop, control socket and UIX client. Only gadget operations
 * are stubbed. Keep every socket and lock inside the test directory. */
#include <assert.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/wait.h>

#define USB_MODE_DIR "."
#define QUICK_START_ACTIVE "quick-start"
#define DISPLAY_LOCK "display.lock"
#define USB_PLUGIN_LOCK "plugin.lock"
#define BMC_STATUS_PATH "battery"
#define CTL_SOCK_PATH "control.sock"
#define DRM_IPC_SOCKET_PATH "drm.sock"
#include "../src/ctl_sock.c"
#include "../src/ui_ipc.c"
#include "../src/manager.c"

static int started[2];
static int start(uf_event_sink_t *sink) { (void)sink; return 0; }
static void stop(void) {}
static const usb_func_ops_t greeter = { .name = "greeter", .start = start, .stop = stop };
const usb_func_ops_t *usb_func_table[USB_FUNC_COUNT] = { &greeter };
const usb_func_ops_t *usb_func_by_name(const char *name, usb_func_id_t *id) {
    (void)name;
    (void)id;
    return NULL;
}
int gadget_init(void) { return 0; }
int gadget_prepare(const gadget_func_cfg_t *cfg) { (void)cfg; return 0; }
int gadget_bind_udc(void) { return write(started[1], "1", 1) == 1 ? 0 : -1; }
void gadget_unbind_udc(void) {}
void gadget_teardown_all(void) {}
int gadget_cleanup_display(void) { return 0; }
int gadget_frame_number(void) { return -1; }

static void stop_manager(int sig) {
    (void)sig;
    manager_request_stop();
}

static void control(const char *cmd, const char *expected) {
    struct sockaddr_un addr = { .sun_family = AF_UNIX, .sun_path = CTL_SOCK_PATH };
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    assert(fd >= 0 && !connect(fd, (struct sockaddr *)&addr, sizeof(addr)));
    assert(write(fd, cmd, strlen(cmd)) == (ssize_t)strlen(cmd));
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    assert(poll(&pfd, 1, 1000) == 1);
    char reply[256] = {0};
    assert(read(fd, reply, sizeof(reply) - 1) > 0 && strstr(reply, expected));
    close(fd);
}

static void check_manager(int server) {
    /* A zero backlog on Linux allows one queued connection. Do not accept
     * it until the manager has processed both menu and status. */
    ui_ipc_client_t blocker;
    assert(ui_ipc_connect(&blocker) == 0);
    control("menu", "OK");
    control("status", "OK state=GREETER func=greeter");
    int fd = accept(server, NULL, NULL);
    assert(fd >= 0);
    close(fd);
    ui_ipc_disconnect(&blocker);

    control("menu", "OK");
    fd = accept(server, NULL, NULL);
    assert(fd >= 0);
    uix_req_t req;
    assert(read(fd, &req, sizeof(req)) == 12 && req.type == IPC_REQ_UIX_USB_SELECT_START);
    assert(req.usb_select_start.func_mask & UIX_USB_SELECT_MANUAL);
    uint32_t session[] = { IPC_RESP_OK, 42 };
    assert(write(fd, session, sizeof(session)) == sizeof(session));
    control("status", "OK state=ASKING");
    assert(read(fd, &req, sizeof(req)) == 8 && req.type == IPC_REQ_UIX_SESSION_POLL);
    assert(req.session.session_id == 42);
    uint32_t done[] = { IPC_RESP_OK, UIX_CANCELLED, 0 };
    assert(write(fd, done, sizeof(done)) == sizeof(done));
    control("status", "OK state=GREETER func=greeter");
    close(fd);
}

static void check_send(int server) {
    ui_ipc_client_t ui;
    assert(ui_ipc_connect(&ui) == 0);
    int peer = accept(server, NULL, NULL);
    assert(peer >= 0);
    int limit = 4096;
    assert(!setsockopt(ui.fd, SOL_SOCKET, SO_SNDBUF, &limit, sizeof(limit)));
    while (send(ui.fd, "x", 1, MSG_DONTWAIT) == 1) {}
    assert(errno == EAGAIN);
    int64_t start_ms = now_ms();
    assert(ui_ipc_session_cancel(&ui, 12) == -1);
    assert(now_ms() - start_ms < 1000);
    ui_ipc_disconnect(&ui);
    close(peer);

    assert(ui_ipc_connect(&ui) == 0);
    peer = accept(server, NULL, NULL);
    assert(peer >= 0);
    close(peer);
    assert(ui_ipc_session_cancel(&ui, 12) == -1); /* no SIGPIPE */
    ui_ipc_disconnect(&ui);
}

static void check_timeout(int server) {
    ui_ipc_client_t ui;
    assert(ui_ipc_connect(&ui) == 0);
    int peer = accept(server, NULL, NULL);
    assert(peer >= 0);
    uint32_t session = 0;
    int64_t start_ms = now_ms();
    assert(ui_ipc_confirm_start(&ui, "FIDO", "", 30000, &session) == -1);
    assert(now_ms() - start_ms >= 1900 && now_ms() - start_ms < 3500 && !session);
    ui_ipc_disconnect(&ui);
    close(peer);
}

int main(void) {
    alarm(20);
    char tmp[] = "/tmp/usb-uix-test.XXXXXX";
    assert(mkdtemp(tmp) && !chdir(tmp) && !pipe(started));
    struct sockaddr_un addr = { .sun_family = AF_UNIX, .sun_path = DRM_IPC_SOCKET_PATH };
    int server = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    assert(server >= 0 && !bind(server, (struct sockaddr *)&addr, sizeof(addr)));
    assert(!listen(server, 0));
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        alarm(20);
        close(started[0]);
        close(server);
        signal(SIGTERM, stop_manager);
        int rc = manager_run(&(manager_cfg_t){0});
        close(started[1]);
        _exit(rc);
    }
    close(started[1]);
    char c;
    assert(read(started[0], &c, 1) == 1);
    close(started[0]);
    for (int i = 0; i < 3; ++i) {
        check_manager(server);
        check_send(server);
        check_timeout(server);
    }
    int status;
    assert(!kill(child, SIGTERM) && waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(server);
    assert(!unlink(DRM_IPC_SOCKET_PATH) && !unlink(USB_PLUGIN_LOCK) && !unlink(DISPLAY_LOCK));
    assert(!chdir("/") && !rmdir(tmp));
    puts("PASS: manager status, UIX queue saturation, peer close, timeout and retry");
    return 0;
}
