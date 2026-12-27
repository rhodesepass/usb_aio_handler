/* Launch the BLE entry point in a separate process with real flock and
 * SOCK_SEQPACKET. ConfigFS and endpoint events are supplied by this fixture. */
#include <assert.h>
#include <stdlib.h>
#include <sys/wait.h>

#define USB_PLUGIN_LOCK "plugin.lock"
#define CTL_SOCK_PATH "control.sock"
#define BMC_HCI_PATH "fake-hci"
#define BMC_STATUS_PATH "power"
#include "../src/ctl_sock.c"
#include "../src/usb_plugin.c"
#define main ble_entry
#include "../src/funcs/ble/ble_main.c"
#undef main

enum scenario { STOP, CRASH, DISCONNECT, FAILURE, SERVER_GONE };
static enum scenario scenario;
static int control, ready[2], frame;
static bool bound, active;

int gadget_init(void) { return 0; }
int gadget_prepare(const gadget_func_cfg_t *cfg) {
    assert(cfg->bluetooth && cfg->id_product == 0x0207);
    return 0;
}
int gadget_bind_udc(void) {
    assert(active && !bound);
    bound = true;
    assert(write(ready[1], "x", 1) == 1);
    return 0;
}
void gadget_unbind_udc(void) { bound = false; }
void gadget_teardown_all(void) { assert(!bound && !active); }
int gadget_frame_number(void) { return frame; }

static int start(uf_event_sink_t *sink) {
    active = true;
    sink->emit(sink, scenario == FAILURE ? UF_EVT_FATAL : UF_EVT_ENABLE);
    if (scenario == DISCONNECT) sink->emit(sink, UF_EVT_DISABLE);
    return 0;
}

static void stop(void) {
    assert(!bound);
    active = false;
}

const usb_func_ops_t ble_ops = { .id_product = 0x0207, .start = start, .stop = stop };

static void accept_plugin(int fd, const char *cmd, char *reply, size_t cap) {
    assert(!strcmp(cmd, "acquire ble"));
    control = dup(fd);
    assert(control >= 0);
    snprintf(reply, cap, "OK");
}

static void session(int server, int lock, enum scenario which) {
    scenario = which;
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        close(server);
        close(lock);
        close(ready[0]);
        int rc = ble_entry(2, (char *[]){ "usb_ble", "--usb", NULL });
        _exit(rc);
    }
    ctl_sock_process(server, accept_plugin);
    char msg[16];
    assert(read(ready[0], msg, 1) == 1);
    if (which == STOP || which == CRASH || which == SERVER_GONE) {
        assert(flock(lock, LOCK_EX | LOCK_NB) < 0 && errno == EWOULDBLOCK);
        usb_plugin_t other;
        assert(usb_plugin_acquire(&other, "other") < 0 && errno == EWOULDBLOCK);
        if (which == STOP) assert(write(control, "stop", 4) == 4);
        if (which == CRASH) assert(!kill(pid, SIGKILL));
        if (which == SERVER_GONE) close(control);
    }
    if (which == FAILURE)
        assert(read(control, msg, sizeof(msg)) == 6 && !memcmp(msg, "failed", 6));
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    if (which == CRASH) assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    else assert(WIFEXITED(status) && WEXITSTATUS(status) == (which == FAILURE));
    if (which != SERVER_GONE) close(control);
    assert(!flock(lock, LOCK_EX | LOCK_NB));
    assert(!flock(lock, LOCK_UN));
}

static void check_unplug(void) {
    bus_watch_t watch = { .frame = -1, .suspended = 1000 };
    FILE *f = fopen(BMC_STATUS_PATH, "w");
    assert(f && fputs("Not charging\n", f) >= 0 && !fclose(f));
    for (int ms = 1000; ms <= 12000; ms += 250) assert(!unplugged(&watch, ms));
    f = fopen(BMC_STATUS_PATH, "w");
    assert(f && fputs("Discharging\n", f) >= 0 && !fclose(f));
    watch.suspended = 0;
    ++frame;
    for (int ms = 12250; ms < 18750; ms += 250) assert(!unplugged(&watch, ms));
    assert(unplugged(&watch, 18750));
    assert(!unlink(BMC_STATUS_PATH));
}

int main(void) {
    alarm(20);
    char tmp[] = "/tmp/usb-plugin-test.XXXXXX";
    assert(mkdtemp(tmp) && !chdir(tmp));
    int lock = open(USB_PLUGIN_LOCK, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    int hci = open(BMC_HCI_PATH, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    int server = ctl_sock_open();
    assert(lock >= 0 && hci >= 0 && server >= 0 && !pipe(ready));
    close(hci);
    for (int i = 0; i < 3; ++i) {
        session(server, lock, STOP);
        session(server, lock, CRASH);
        session(server, lock, DISCONNECT);
        session(server, lock, FAILURE);
        session(server, lock, SERVER_GONE);
    }
    check_unplug();
    ctl_sock_close(server);
    close(ready[0]);
    close(ready[1]);
    close(lock);
    assert(!unlink(BMC_HCI_PATH) && !unlink(USB_PLUGIN_LOCK));
    assert(!chdir("/") && !rmdir(tmp));
    puts("PASS: USB plugin IPC, lock contention, stop, crash, restart, failure and unplug");
    return 0;
}
