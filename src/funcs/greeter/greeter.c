/*
 * greeter：最简 HID function，唯一职责是让主机枚举并下发 SET_CONFIGURATION，
 * 从而拿到 FUNCTIONFS_ENABLE —— 这是本机唯一可靠的"主机存在"信号（无法探测 VBUS/插拔）。
 *
 * 不用 0-EP vendor 接口：Windows 对无驱动设备不保证下发 SET_CONFIGURATION，
 * 收不到 ENABLE 整个流程就起不来。HID 三大系统 inbox 驱动必然配置。
 */
#include "greeter.h"
#include "aio_log.h"
#include "aio_util.h"

#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/usb/ch9.h>
#include <linux/usb/functionfs.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define HID_DT_HID 0x21
#define HID_DT_REPORT 0x22
#define HID_REQ_GET_IDLE 0x02
#define HID_REQ_GET_PROTOCOL 0x03

/* vendor page，1 个 8 字节 input report。主机永远读不到数据（NAK），挂上驱动即可 */
static const uint8_t k_report_desc[] = {
    0x06, 0x00, 0xff, /* USAGE_PAGE (Vendor) */
    0x09, 0x01,       /* USAGE (1) */
    0xa1, 0x01,       /* COLLECTION (Application) */
    0x09, 0x02,       /*   USAGE (2) */
    0x15, 0x00,       /*   LOGICAL_MINIMUM (0) */
    0x26, 0xff, 0x00, /*   LOGICAL_MAXIMUM (255) */
    0x75, 0x08,       /*   REPORT_SIZE (8) */
    0x95, 0x08,       /*   REPORT_COUNT (8) */
    0x81, 0x02,       /*   INPUT (Data,Var,Abs) */
    0xc0              /* END_COLLECTION */
};

#pragma pack(push, 1)
struct hid_class_desc {
    uint8_t bLength;
    uint8_t bDescriptorType;
    uint16_t bcdHID;
    uint8_t bCountryCode;
    uint8_t bNumDescriptors;
    uint8_t bReportType;
    uint16_t wReportLength;
};
#pragma pack(pop)

static struct {
    int ep0_fd;
    pthread_t thread;
    volatile sig_atomic_t stop;
    bool running;
    uf_event_sink_t *sink;
} G = { .ep0_fd = -1 };

static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static struct hid_class_desc make_hid_desc(void) {
    struct hid_class_desc d = {
        .bLength = sizeof(d),
        .bDescriptorType = HID_DT_HID,
        .bcdHID = htole16(0x0111),
        .bNumDescriptors = 1,
        .bReportType = HID_DT_REPORT,
        .wReportLength = htole16(sizeof(k_report_desc)),
    };
    return d;
}

static size_t append_speed(uint8_t *buf) {
    size_t n = 0;
    struct usb_interface_descriptor intf;
    memset(&intf, 0, sizeof(intf));
    intf.bLength = sizeof(intf);
    intf.bDescriptorType = USB_DT_INTERFACE;
    intf.bNumEndpoints = 1;
    intf.bInterfaceClass = USB_CLASS_HID;
    intf.iInterface = 1;
    memcpy(buf + n, &intf, sizeof(intf)); n += sizeof(intf);

    struct hid_class_desc hid = make_hid_desc();
    memcpy(buf + n, &hid, sizeof(hid)); n += sizeof(hid);

    struct usb_endpoint_descriptor_no_audio ep;
    memset(&ep, 0, sizeof(ep));
    ep.bLength = sizeof(ep);
    ep.bDescriptorType = USB_DT_ENDPOINT;
    ep.bEndpointAddress = 0x81;
    ep.bmAttributes = USB_ENDPOINT_XFER_INT;
    ep.wMaxPacketSize = htole16(8);
    ep.bInterval = 10;
    memcpy(buf + n, &ep, sizeof(ep)); n += sizeof(ep);
    return n;
}

static bool write_full(int fd, const uint8_t *data, size_t len) {
    size_t done = 0;
    while (done < len) {
        ssize_t w = write(fd, data + done, len - done);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        done += (size_t)w;
    }
    return true;
}

static int write_descriptors(int fd) {
    uint8_t buf[256];
    put_le32(buf + 0, FUNCTIONFS_DESCRIPTORS_MAGIC_V2);
    put_le32(buf + 8, FUNCTIONFS_HAS_FS_DESC | FUNCTIONFS_HAS_HS_DESC);
    size_t n = 12;
    put_le32(buf + n, 3); n += 4; /* fs: intf + hid + 1 ep */
    put_le32(buf + n, 3); n += 4; /* hs */
    n += append_speed(buf + n);
    n += append_speed(buf + n);
    put_le32(buf + 4, (uint32_t)n);
    if (!write_full(fd, buf, n)) return -1;

    static const char str[] = "ePass USB Selector";
    uint8_t s[64];
    put_le32(s + 0, FUNCTIONFS_STRINGS_MAGIC);
    put_le32(s + 8, 1);
    put_le32(s + 12, 1);
    size_t m = 16;
    s[m++] = 0x09; s[m++] = 0x04;
    memcpy(s + m, str, sizeof(str)); m += sizeof(str);
    put_le32(s + 4, (uint32_t)m);
    if (!write_full(fd, s, m)) return -1;
    return 0;
}

static void handle_setup(const struct usb_ctrlrequest *ctrl) {
    uint16_t wValue = le16toh(ctrl->wValue);
    uint16_t wLength = le16toh(ctrl->wLength);
    bool dir_in = (ctrl->bRequestType & USB_DIR_IN) != 0;
    uint8_t dummy[64];

    if (ctrl->bRequest == USB_REQ_GET_DESCRIPTOR && dir_in) {
        uint8_t dtype = (uint8_t)(wValue >> 8);
        if (dtype == HID_DT_REPORT) {
            size_t n = sizeof(k_report_desc);
            if (n > wLength) n = wLength;
            write_full(G.ep0_fd, k_report_desc, n);
            return;
        }
        if (dtype == HID_DT_HID) {
            struct hid_class_desc hid = make_hid_desc();
            size_t n = sizeof(hid);
            if (n > wLength) n = wLength;
            write_full(G.ep0_fd, (const uint8_t *)&hid, n);
            return;
        }
    }
    if ((ctrl->bRequestType & USB_TYPE_MASK) == USB_TYPE_CLASS &&
        (ctrl->bRequest == HID_REQ_GET_IDLE || ctrl->bRequest == HID_REQ_GET_PROTOCOL)) {
        uint8_t v = 0;
        write_full(G.ep0_fd, &v, 1);
        return;
    }
    if (dir_in) {
        write_full(G.ep0_fd, dummy, 0);
    } else {
        size_t want = wLength < sizeof(dummy) ? wLength : sizeof(dummy);
        ssize_t r = read(G.ep0_fd, dummy, want);
        (void)r;
    }
}

static void *ep0_thread(void *arg) {
    (void)arg;
    while (!G.stop) {
        struct pollfd pfd = { .fd = G.ep0_fd, .events = POLLIN };
        int pr = poll(&pfd, 1, 500);
        if (pr < 0) {
            if (errno == EINTR) continue;
            log_error("greeter: poll(ep0): %s", strerror(errno));
            G.sink->emit(G.sink, UF_EVT_FATAL);
            break;
        }
        if (pr == 0 || !(pfd.revents & POLLIN)) continue;

        struct usb_functionfs_event ev[4];
        ssize_t n = read(G.ep0_fd, ev, sizeof(ev));
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            log_error("greeter: read(ep0): %s", strerror(errno));
            G.sink->emit(G.sink, UF_EVT_FATAL);
            break;
        }
        for (size_t i = 0; i < (size_t)n / sizeof(ev[0]); i++) {
            switch (ev[i].type) {
                case FUNCTIONFS_ENABLE:  G.sink->emit(G.sink, UF_EVT_ENABLE);  break;
                case FUNCTIONFS_DISABLE: G.sink->emit(G.sink, UF_EVT_DISABLE); break;
                case FUNCTIONFS_SUSPEND: G.sink->emit(G.sink, UF_EVT_SUSPEND); break;
                case FUNCTIONFS_RESUME:  G.sink->emit(G.sink, UF_EVT_RESUME);  break;
                case FUNCTIONFS_SETUP:   handle_setup(&ev[i].u.setup);         break;
                default: break;
            }
        }
    }
    return NULL;
}

static int greeter_start(uf_event_sink_t *sink) {
    char path[128];
    snprintf(path, sizeof(path), "%s/ep0", greeter_ops.ffs_mount);
    G.ep0_fd = open(path, O_RDWR);
    if (G.ep0_fd < 0) {
        log_error("greeter: open %s: %s", path, strerror(errno));
        return -1;
    }
    if (write_descriptors(G.ep0_fd) != 0) {
        log_error("greeter: write descriptors: %s", strerror(errno));
        close(G.ep0_fd);
        G.ep0_fd = -1;
        return -1;
    }
    G.sink = sink;
    G.stop = 0;
    if (aio_thread_create(&G.thread, ep0_thread, NULL, AIO_STACK_DEFAULT) != 0) {
        close(G.ep0_fd);
        G.ep0_fd = -1;
        return -1;
    }
    G.running = true;
    return 0;
}

static void greeter_stop(void) {
    if (!G.running) return;
    G.stop = 1;
    pthread_join(G.thread, NULL);
    if (G.ep0_fd >= 0) close(G.ep0_fd);
    G.ep0_fd = -1;
    G.running = false;
}

const usb_func_ops_t greeter_ops = {
    .name = "greeter",
    .ffs_instance = "ffs.greeter",
    .ffs_mount = "/dev/ffs-greeter",
    .id_product = 0x0205,
    .needs_os_desc = false,
    .pre_start = NULL,
    .start = greeter_start,
    .stop = greeter_stop,
};
