#include "ble_module.h"
#include "aio_log.h"
#include "gadget.h"
#include "usb_plugin.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef BMC_STATUS_PATH
#define BMC_STATUS_PATH "/sys/class/power_supply/epass-bmc/status"
#endif

static volatile sig_atomic_t stopping;

static void on_signal(int sig) {
    (void)sig;
    stopping = 1;
}

static void notify(uf_event_sink_t *sink, usb_func_event_t event) {
    int fd = *(int *)sink->priv;
    ssize_t n = write(fd, &event, sizeof(event));
    (void)n;
}

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static bool discharging(void) {
    char status[32];
    FILE *f = fopen(BMC_STATUS_PATH, "r");
    if (!f) return false;
    bool lost = fgets(status, sizeof(status), f) && !strcmp(status, "Discharging\n");
    fclose(f);
    return lost;
}

typedef struct {
    int frame;
    int64_t last_sample, changed, suspended, power_lost;
} bus_watch_t;

/* btusb can suspend without unplugging. MUSB can also stop advancing
 * frame_number on a real unplug without reporting DISABLE. */
static bool unplugged(bus_watch_t *watch, int64_t now) {
    if (now - watch->last_sample < 250) return false;
    int frame = gadget_frame_number();
    if (now - watch->last_sample > 1250) {
        watch->power_lost = 0;
        watch->changed = now;
    }
    watch->last_sample = now;
    if (watch->frame != frame) {
        watch->frame = frame;
        watch->changed = now;
    }
    bool inactive = (watch->suspended && now - watch->suspended >= 2000) ||
                    (frame >= 0 && now - watch->changed >= 2000);
    if (!inactive || !discharging()) {
        watch->power_lost = 0;
        return false;
    }
    if (!watch->power_lost) watch->power_lost = now;
    return now - watch->power_lost >= 4500;
}

static int run_session(usb_plugin_t *plugin, int events) {
    struct pollfd fds[] = {
        { .fd = plugin->ctl_fd, .events = POLLIN },
        { .fd = events, .events = POLLIN },
    };
    bool enabled = false;
    bus_watch_t watch = { .frame = -1 };
    while (!stopping) {
        int rc = poll(fds, 2, 250);
        if (rc < 0 && errno == EINTR) continue;
        if (rc < 0) return -1;
        if (fds[0].revents && usb_plugin_stop_requested(plugin)) break;
        if (fds[1].revents) {
            usb_func_event_t event;
            if (read(events, &event, sizeof(event)) != sizeof(event)) return -1;
            switch (event) {
                case UF_EVT_FATAL: return enabled ? 0 : -1;
                case UF_EVT_DISABLE: return 0;
                case UF_EVT_ENABLE: enabled = true; break;
                case UF_EVT_SUSPEND: watch.suspended = now_ms(); break;
                case UF_EVT_RESUME: watch = (bus_watch_t){ .frame = -1 }; break;
            }
        }
        if (enabled && unplugged(&watch, now_ms())) break;
    }
    return 0;
}

static int run_gadget(usb_plugin_t *plugin) {
    int events[2];
    if (pipe2(events, O_CLOEXEC | O_NONBLOCK)) return -1;
    uf_event_sink_t sink = { .emit = notify, .priv = &events[1], .id = USB_FUNC_COUNT };
    gadget_func_cfg_t cfg = {
        .ffs_instance = ble_ops.ffs_instance,
        .ffs_mount = ble_ops.ffs_mount,
        .product = ble_ops.product,
        .id_product = ble_ops.id_product,
        .bluetooth = true,
    };
    int rc = -1;
    if (access(BMC_HCI_PATH, R_OK | W_OK) == 0 && !gadget_init() &&
        !gadget_prepare(&cfg) && !ble_ops.start(&sink)) {
        if (!gadget_bind_udc()) rc = run_session(plugin, events[0]);
        gadget_unbind_udc();
        ble_ops.stop();
    }
    gadget_teardown_all();
    close(events[0]);
    close(events[1]);
    return rc;
}

int main(int argc, char **argv) {
    if (argc != 2 || strcmp(argv[1], "--usb")) {
        fprintf(stderr, "usage: %s --usb\n", argv[0]);
        return 2;
    }
    struct sigaction sa = { .sa_handler = on_signal };
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    usb_plugin_t plugin;
    if (usb_plugin_acquire(&plugin, "ble")) {
        log_error("ble: acquire: %s", strerror(errno));
        return 1;
    }
    int rc = run_gadget(&plugin);
    usb_plugin_release(&plugin, rc != 0 && !stopping);
    return rc ? 1 : 0;
}
