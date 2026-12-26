/* Bluetooth HCI USB transport. Only the BMC sees H4 packet type bytes.
 * The host owns the controller for one configured USB session. */
#include "ble_module.h"
#include "aio_log.h"
#include "aio_util.h"

#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/usb/functionfs.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* The board kernel supports this ioctl even with older SDK headers. */
#ifndef FUNCTIONFS_ENDPOINT_ENABLE_ZLP
#define FUNCTIONFS_ENDPOINT_ENABLE_ZLP _IOW('g', 134, __u32)
#endif
#define BMC_HCI_COMPAT _IO('H', 1)
#define H4_MAX (1 + 4 + 1024)
#define HCI_CONFIG_MS 10000
#define HCI_RETRY_MS 250

enum { H4_CMD = 1, H4_ACL = 2, H4_EVENT = 4 };
enum { CONTROL, EVENT_IN, ACL_IN, ACL_OUT, EP_COUNT };

static struct {
    uf_event_sink_t sink;
    int ep[EP_COUNT], hci, queue[2];
    unsigned packet_size;
    pthread_t control, workers[3];
    unsigned started;
    bool running;
    atomic_bool stop;
} B;

struct speed_desc {
    struct usb_interface_descriptor intf;
    struct usb_endpoint_descriptor_no_audio event, acl_in, acl_out;
} __attribute__((packed));

static struct speed_desc speed_desc(unsigned bulk_size) {
    return (struct speed_desc) {
        .intf = {
            .bLength = USB_DT_INTERFACE_SIZE, .bDescriptorType = USB_DT_INTERFACE,
            .bNumEndpoints = 3, .bInterfaceClass = USB_CLASS_WIRELESS_CONTROLLER,
            .bInterfaceSubClass = 1, .bInterfaceProtocol = 1,
        },
        .event = { USB_DT_ENDPOINT_SIZE, USB_DT_ENDPOINT, 0x81,
                   USB_ENDPOINT_XFER_INT, htole16(64), 1 },
        .acl_in = { USB_DT_ENDPOINT_SIZE, USB_DT_ENDPOINT, 0x82,
                    USB_ENDPOINT_XFER_BULK, htole16(bulk_size), 0 },
        .acl_out = { USB_DT_ENDPOINT_SIZE, USB_DT_ENDPOINT, 0x02,
                     USB_ENDPOINT_XFER_BULK, htole16(bulk_size), 0 },
    };
}

static int write_descriptors(int fd) {
    const struct {
        struct usb_functionfs_descs_head_v2 header;
        uint32_t fs_count, hs_count;
        struct speed_desc fs, hs;
    } __attribute__((packed)) desc = {
        .header = {
            .magic = htole32(FUNCTIONFS_DESCRIPTORS_MAGIC_V2),
            .length = htole32(sizeof(desc)),
            /* btusb sends commands to the device, not just interface 0. */
            .flags = htole32(FUNCTIONFS_HAS_FS_DESC | FUNCTIONFS_HAS_HS_DESC |
                             FUNCTIONFS_ALL_CTRL_RECIP),
        },
        .fs_count = htole32(4), .hs_count = htole32(4),
        .fs = speed_desc(64), .hs = speed_desc(512),
    };
    const struct usb_functionfs_strings_head strings = {
        .magic = htole32(FUNCTIONFS_STRINGS_MAGIC), .length = htole32(sizeof(strings)),
    };
    if (write(fd, &desc, sizeof(desc)) != sizeof(desc) ||
        write(fd, &strings, sizeof(strings)) != sizeof(strings)) return -1;
    return 0;
}

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* The manager unbinds the UDC before stop(), releasing any active transfers.
 * Never join an endpoint thread from ep0 while the gadget is still bound. */
static void finish(usb_func_event_t event, const char *what) {
    if (atomic_exchange(&B.stop, true)) return;
    if (what) log_error("ble: %s: %s", what, strerror(errno));
    B.sink.emit(&B.sink, event);
}

/* Unbinding the gadget can wake a blocked endpoint before ep0 receives
 * DISABLE. Both notifications describe the same disconnect. */
static void endpoint_error(const char *what) {
    if (errno == ESHUTDOWN) finish(UF_EVT_DISABLE, NULL);
    else finish(UF_EVT_FATAL, what);
}

static int send_h4(int fd, const uint8_t *frame, size_t len) {
    int64_t deadline = now_ms() + HCI_RETRY_MS;
    while (!B.stop) {
        ssize_t n = fd == B.hci ? write(fd, frame, len)
                                : send(fd, frame, len, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n == (ssize_t)len) return 0;
        if (n >= 0) errno = EIO; /* Each write is an entire frame. */
        if (errno != EAGAIN && errno != EINTR) break;
        if (now_ms() >= deadline) {
            errno = ETIMEDOUT;
            break;
        }
        usleep(1000);
    }
    return -1;
}

static size_t acl_length(const uint8_t *h4) {
    return 5u + h4[3] + ((size_t)h4[4] << 8);
}

static void *acl_out_thread(void *arg) {
    (void)arg;
    uint8_t usb[512], frame[H4_MAX] = { H4_ACL };
    size_t used = 1;
    while (!B.stop) {
        /* btusb does not append a ZLP to an exact multiple of maxpacket.
         * A larger read could wait forever for the next ACL transfer. */
        ssize_t n = read(B.ep[ACL_OUT], usb, B.packet_size);
        if (n < 0) {
            if (errno == EINTR) continue;
            endpoint_error("ACL OUT");
            break;
        }
        for (ssize_t i = 0; i < n; ++i) {
            frame[used++] = usb[i];
            if (used < 5) continue;
            size_t total = acl_length(frame);
            if (total > sizeof(frame)) {
                errno = EMSGSIZE;
                finish(UF_EVT_FATAL, "ACL length");
                return NULL;
            }
            if (used == total) {
                if (send_h4(B.hci, frame, used)) {
                    finish(UF_EVT_FATAL, "BMC ACL");
                    return NULL;
                }
                used = 1;
            }
        }
    }
    return NULL;
}

static bool valid_rx(const uint8_t *p, size_t n) {
    return (n >= 3 && p[0] == H4_EVENT && n == 3u + p[2]) ||
           (n >= 5 && p[0] == H4_ACL && n == acl_length(p));
}

/* FunctionFS can block a synchronous IN transfer even with O_NONBLOCK.
 * Keep pulling the BMC during USB suspend to maintain its lease. The bounded
 * packet queue preserves ordering and fails the session on prolonged overload. */
static void *bmc_thread(void *arg) {
    (void)arg;
    uint8_t frame[H4_MAX];
    unsigned delay_us = 1000;
    while (!B.stop) {
        ssize_t n = read(B.hci, frame, sizeof(frame));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) {
            usleep(delay_us);
            if (delay_us < 8000) delay_us *= 2;
            continue;
        }
        if (n < 0 || !valid_rx(frame, n)) {
            if (n >= 0) errno = EPROTO;
            finish(UF_EVT_FATAL, "BMC receive");
            break;
        }
        delay_us = 1000;
        if (send_h4(B.queue[0], frame, n)) {
            finish(UF_EVT_FATAL, "USB IN queue");
            break;
        }
    }
    return NULL;
}

static void *usb_in_thread(void *arg) {
    (void)arg;
    uint8_t frame[H4_MAX];
    while (!B.stop) {
        ssize_t n = recv(B.queue[1], frame, sizeof(frame), 0);
        if (n < 0 && errno == EINTR) continue;
        if (B.stop) break;
        if (n <= 0) {
            if (!n) errno = EPIPE;
            finish(UF_EVT_FATAL, "USB IN dequeue");
            break;
        }
        int fd = B.ep[frame[0] == H4_EVENT ? EVENT_IN : ACL_IN];
        ssize_t written = write(fd, frame + 1, n - 1);
        if (written != n - 1) {
            if (written >= 0) errno = EIO;
            endpoint_error("USB IN");
            break;
        }
    }
    return NULL;
}

static int enable(void) {
    struct usb_endpoint_descriptor ep = { 0 };
    uint32_t zlp = 1;
    if (ioctl(B.ep[ACL_OUT], FUNCTIONFS_ENDPOINT_DESC, &ep) ||
        ioctl(B.ep[ACL_IN], FUNCTIONFS_ENDPOINT_ENABLE_ZLP, &zlp)) return -1;
    B.packet_size = le16toh(ep.wMaxPacketSize);
    if (B.packet_size != 64 && B.packet_size != 512) {
        errno = EPROTO;
        return -1;
    }
    B.hci = open(BMC_HCI_PATH, O_RDWR | O_CLOEXEC);
    if (B.hci < 0) return -1;
    const char *compat = getenv("EPASS_HCI_COMPAT");
    if (compat && strcmp(compat, "1") == 0 &&
        ioctl(B.hci, BMC_HCI_COMPAT, 0)) return -1;

    void *(*const tasks[])(void *) = { usb_in_thread, bmc_thread, acl_out_thread };
    for (unsigned i = 0; i < sizeof(tasks) / sizeof(tasks[0]); ++i) {
        if (B.stop) return -1;
        int rc = aio_thread_create(&B.workers[i], tasks[i], NULL, AIO_STACK_DEFAULT);
        if (rc) {
            errno = rc;
            return -1;
        }
        ++B.started;
    }
    return 0;
}

static int handle_setup(const struct usb_ctrlrequest *req) {
    uint8_t frame[1 + 3 + 255] = { H4_CMD };
    unsigned len = le16toh(req->wLength);
    if (B.hci < 0 || (req->bRequestType != (USB_TYPE_CLASS | USB_RECIP_DEVICE) &&
                      req->bRequestType != (USB_TYPE_CLASS | USB_RECIP_INTERFACE)) ||
        (req->bRequest != 0 && req->bRequest != 0xe0) || req->wValue || req->wIndex ||
        len < 3 || len >= sizeof(frame)) {
        /* An access opposite the setup direction asks FunctionFS to STALL. */
        ssize_t r = (req->bRequestType & USB_DIR_IN) ? read(B.ep[CONTROL], frame, 0)
                                                    : write(B.ep[CONTROL], frame, 0);
        return r < 0 && errno != EL2HLT && errno != EIDRM ? -1 : 0;
    }
    ssize_t n = read(B.ep[CONTROL], frame + 1, len);
    if (n < 0 && errno == EIDRM) return 0; /* Setup superseded by a bus event. */
    if (n != (ssize_t)len || len != 3u + frame[3]) {
        if (n >= 0) errno = EPROTO;
        return -1;
    }
    return send_h4(B.hci, frame, len + 1);
}

static void *control_thread(void *arg) {
    (void)arg;
    int64_t deadline = now_ms() + HCI_CONFIG_MS;
    while (!B.stop) {
        if (B.hci < 0 && now_ms() >= deadline) {
            errno = ETIMEDOUT;
            finish(UF_EVT_FATAL, "host configuration");
            break;
        }
        struct pollfd pfd = { .fd = B.ep[CONTROL], .events = POLLIN };
        int rc = poll(&pfd, 1, 100);
        if (rc < 0 && errno == EINTR) continue;
        if (!rc || B.stop) continue;
        if (rc < 0 || !(pfd.revents & POLLIN)) {
            if (rc >= 0) errno = EIO;
            finish(UF_EVT_FATAL, "poll ep0");
            break;
        }
        struct usb_functionfs_event ev;
        ssize_t n = read(pfd.fd, &ev, sizeof(ev));
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EIDRM)) continue;
        if (n != sizeof(ev)) {
            if (n >= 0) errno = EIO;
            finish(UF_EVT_FATAL, "ep0 event");
            break;
        }
        switch (ev.type) {
            case FUNCTIONFS_ENABLE:
                if (B.hci >= 0) {
                    /* A fast disconnect/reconnect can replace a queued DISABLE. */
                    finish(UF_EVT_DISABLE, NULL);
                } else if (enable()) {
                    finish(UF_EVT_FATAL, "enable");
                } else {
                    B.sink.emit(&B.sink, UF_EVT_ENABLE);
                }
                break;
            case FUNCTIONFS_DISABLE:
            case FUNCTIONFS_UNBIND:
                finish(UF_EVT_DISABLE, NULL);
                break;
            case FUNCTIONFS_SUSPEND: B.sink.emit(&B.sink, UF_EVT_SUSPEND); break;
            case FUNCTIONFS_RESUME: B.sink.emit(&B.sink, UF_EVT_RESUME); break;
            case FUNCTIONFS_SETUP:
                if (handle_setup(&ev.u.setup)) finish(UF_EVT_FATAL, "HCI command");
                break;
            default: break;
        }
    }
    return NULL;
}

static void close_fds(void) {
    if (B.hci >= 0) close(B.hci);
    for (int i = 0; i < EP_COUNT; ++i)
        if (B.ep[i] >= 0) close(B.ep[i]);
    for (int i = 0; i < 2; ++i)
        if (B.queue[i] >= 0) close(B.queue[i]);
}

static int ble_start(uf_event_sink_t *sink) {
    B.sink = *sink;
    B.stop = false;
    B.started = 0;
    B.hci = B.queue[0] = B.queue[1] = -1;
    for (int i = 0; i < EP_COUNT; ++i) B.ep[i] = -1;
    for (int i = 0; i < EP_COUNT; ++i) {
        char path[64];
        snprintf(path, sizeof(path), "%s/ep%d", ble_ops.ffs_mount, i);
        B.ep[i] = open(path, O_RDWR | O_CLOEXEC | O_NONBLOCK);
        if (B.ep[i] < 0 || (i == CONTROL && write_descriptors(B.ep[i]))) goto fail;
    }
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, B.queue)) goto fail;
    int rc = aio_thread_create(&B.control, control_thread, NULL, AIO_STACK_DEFAULT);
    if (rc) {
        errno = rc;
        goto fail;
    }
    B.running = true;
    return 0;

fail:
    log_error("ble: start: %s", strerror(errno));
    close_fds();
    return -1;
}

static void ble_stop(void) {
    if (!B.running) return;
    B.stop = true;
    shutdown(B.queue[0], SHUT_RDWR);
    pthread_join(B.control, NULL);
    for (unsigned i = 0; i < B.started; ++i) pthread_join(B.workers[i], NULL);
    close_fds();
    B.running = false;
}

const usb_func_ops_t ble_ops = {
    .name = "ble",
    .ffs_instance = "ffs.ble",
    .ffs_mount = "/dev/ffs-ble",
    .product = "ePass BLE Adapter",
    .id_product = 0x0207,
    .start = ble_start,
    .stop = ble_stop,
};
