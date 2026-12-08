#include "ffs_hid.h"

#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/usb/ch9.h>
#include <linux/usb/functionfs.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* HID class request codes */
#define HID_REQ_GET_REPORT 0x01
#define HID_REQ_GET_IDLE 0x02
#define HID_REQ_GET_PROTOCOL 0x03
#define HID_REQ_SET_REPORT 0x09
#define HID_REQ_SET_IDLE 0x0A
#define HID_REQ_SET_PROTOCOL 0x0B

#define HID_DT_HID 0x21
#define HID_DT_REPORT 0x22

/* FIDO U2F HID report descriptor（FIDO CTAP 规范附录 B） */
static const uint8_t k_report_desc[] = {
    0x06, 0xd0, 0xf1, /* USAGE_PAGE (FIDO Alliance) */
    0x09, 0x01,       /* USAGE (CTAPHID) */
    0xa1, 0x01,       /* COLLECTION (Application) */
    0x09, 0x20,       /*   USAGE (Input Report Data) */
    0x15, 0x00,       /*   LOGICAL_MINIMUM (0) */
    0x26, 0xff, 0x00, /*   LOGICAL_MAXIMUM (255) */
    0x75, 0x08,       /*   REPORT_SIZE (8) */
    0x95, 0x40,       /*   REPORT_COUNT (64) */
    0x81, 0x02,       /*   INPUT (Data,Var,Abs) */
    0x09, 0x21,       /*   USAGE (Output Report Data) */
    0x15, 0x00,       /*   LOGICAL_MINIMUM (0) */
    0x26, 0xff, 0x00, /*   LOGICAL_MAXIMUM (255) */
    0x75, 0x08,       /*   REPORT_SIZE (8) */
    0x95, 0x40,       /*   REPORT_COUNT (64) */
    0x91, 0x02,       /*   OUTPUT (Data,Var,Abs) */
    0xc0              /* END_COLLECTION */
};

/* HID class descriptor（紧跟 interface，先于 endpoints） */
#pragma pack(push, 1)
struct hid_class_desc {
    uint8_t bLength;
    uint8_t bDescriptorType; /* 0x21 */
    uint16_t bcdHID;
    uint8_t bCountryCode;
    uint8_t bNumDescriptors;
    uint8_t bReportType; /* 0x22 */
    uint16_t wReportLength;
};
#pragma pack(pop)

static void put_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)(v >> 8);
}
static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v);
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static struct hid_class_desc make_hid_desc(void) {
    struct hid_class_desc d;
    d.bLength = sizeof(d);
    d.bDescriptorType = HID_DT_HID;
    d.bcdHID = htole16(0x0111);
    d.bCountryCode = 0;
    d.bNumDescriptors = 1;
    d.bReportType = HID_DT_REPORT;
    d.wReportLength = htole16(sizeof(k_report_desc));
    return d;
}

/* 组一份某速度的功能描述符：interface + HID + 2 interrupt EP */
static size_t append_speed(uint8_t *buf, uint16_t max_packet, uint8_t interval) {
    size_t n = 0;

    struct usb_interface_descriptor intf;
    memset(&intf, 0, sizeof(intf));
    intf.bLength = sizeof(intf);
    intf.bDescriptorType = USB_DT_INTERFACE;
    intf.bNumEndpoints = 2;
    intf.bInterfaceClass = USB_CLASS_HID;
    intf.bInterfaceSubClass = 0;
    intf.bInterfaceProtocol = 0;
    intf.iInterface = 1;
    memcpy(buf + n, &intf, sizeof(intf));
    n += sizeof(intf);

    struct hid_class_desc hid = make_hid_desc();
    memcpy(buf + n, &hid, sizeof(hid));
    n += sizeof(hid);

    struct usb_endpoint_descriptor_no_audio ep;
    memset(&ep, 0, sizeof(ep));
    ep.bLength = sizeof(ep);
    ep.bDescriptorType = USB_DT_ENDPOINT;
    ep.bEndpointAddress = 0x81; /* IN, ep1 */
    ep.bmAttributes = USB_ENDPOINT_XFER_INT;
    ep.wMaxPacketSize = htole16(max_packet);
    ep.bInterval = interval;
    memcpy(buf + n, &ep, sizeof(ep));
    n += sizeof(ep);

    ep.bEndpointAddress = 0x02; /* OUT, ep2 */
    memcpy(buf + n, &ep, sizeof(ep));
    n += sizeof(ep);

    return n;
}

static bool build_descriptors(uint8_t *out, size_t *out_len) {
    /* head_v2: magic(4) length(4) flags(4)，flags 之后跟各速度 count */
    uint8_t *p = out;
    put_le32(p + 0, FUNCTIONFS_DESCRIPTORS_MAGIC_V2);
    /* length 占位，最后回填 */
    put_le32(p + 8, FUNCTIONFS_HAS_FS_DESC | FUNCTIONFS_HAS_HS_DESC);
    size_t n = 12;
    put_le32(p + n, 4); /* fs_count: intf+hid+2ep */
    n += 4;
    put_le32(p + n, 4); /* hs_count */
    n += 4;
    n += append_speed(p + n, 64, 5);  /* FS：中断端点 interval 帧数 */
    n += append_speed(p + n, 64, 5);  /* HS：CTAPHID 固定 64B 报文 */
    put_le32(p + 4, (uint32_t)n);
    *out_len = n;
    return true;
}

static bool build_strings(uint8_t *out, size_t *out_len) {
    static const char *str = "ePass FIDO2";
    size_t slen = strlen(str) + 1;
    uint8_t *p = out;
    put_le32(p + 0, FUNCTIONFS_STRINGS_MAGIC);
    /* length 占位 */
    put_le32(p + 8, 1);  /* str_count */
    put_le32(p + 12, 1); /* lang_count */
    size_t n = 16;
    put_le16(p + n, 0x0409);
    n += 2;
    memcpy(p + n, str, slen);
    n += slen;
    put_le32(p + 4, (uint32_t)n);
    *out_len = n;
    return true;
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

bool ffs_hid_init(ffs_hid_t *h, const char *ffs_mount) {
    memset(h, 0, sizeof(*h));
    h->ep0_fd = h->ep_in_fd = h->ep_out_fd = -1;
    snprintf(h->mount, sizeof(h->mount), "%s", ffs_mount);

    char path[300];
    snprintf(path, sizeof(path), "%s/ep0", ffs_mount);
    h->ep0_fd = open(path, O_RDWR);
    if (h->ep0_fd < 0) {
        perror(path);
        return false;
    }

    uint8_t desc[256];
    uint8_t strs[64];
    size_t desc_len = 0, str_len = 0;
    build_descriptors(desc, &desc_len);
    build_strings(strs, &str_len);
    if (!write_full(h->ep0_fd, desc, desc_len) || !write_full(h->ep0_fd, strs, str_len)) {
        perror("write ep0 descriptors");
        close(h->ep0_fd);
        h->ep0_fd = -1;
        return false;
    }
    return true;
}

void ffs_hid_set_report_cb(ffs_hid_t *h, ffs_hid_report_cb cb, void *ctx) {
    h->on_report = cb;
    h->report_ctx = ctx;
}
void ffs_hid_set_state_cb(ffs_hid_t *h, ffs_hid_state_cb cb, void *ctx) {
    h->on_state = cb;
    h->state_ctx = ctx;
}
void ffs_hid_set_bus_cb(ffs_hid_t *h, ffs_hid_bus_cb cb, void *ctx) {
    h->on_bus = cb;
    h->bus_ctx = ctx;
}

bool ffs_hid_send_report(ffs_hid_t *h, const uint8_t *report, size_t len) {
    if (h->ep_in_fd < 0) return false;
    uint8_t buf[HID_REPORT_SIZE];
    memset(buf, 0, sizeof(buf));
    if (len > HID_REPORT_SIZE) len = HID_REPORT_SIZE;
    memcpy(buf, report, len);
    return write_full(h->ep_in_fd, buf, HID_REPORT_SIZE);
}

static bool open_eps(ffs_hid_t *h) {
    char path[300];
    snprintf(path, sizeof(path), "%s/ep1", h->mount);
    h->ep_in_fd = open(path, O_RDWR);
    snprintf(path, sizeof(path), "%s/ep2", h->mount);
    h->ep_out_fd = open(path, O_RDWR);
    if (h->ep_in_fd < 0 || h->ep_out_fd < 0) {
        if (h->ep_in_fd >= 0) close(h->ep_in_fd);
        if (h->ep_out_fd >= 0) close(h->ep_out_fd);
        h->ep_in_fd = h->ep_out_fd = -1;
        return false;
    }
    return true;
}

static void close_eps(ffs_hid_t *h) {
    if (h->ep_in_fd >= 0) close(h->ep_in_fd);
    if (h->ep_out_fd >= 0) close(h->ep_out_fd);
    h->ep_in_fd = h->ep_out_fd = -1;
}

/* 处理 ep0 SETUP。关键：必须正确应答 GET_DESCRIPTOR(report)，否则 HID 枚举失败。 */
static void handle_setup(ffs_hid_t *h, const struct usb_ctrlrequest *ctrl) {
    uint8_t type = ctrl->bRequestType;
    uint8_t req = ctrl->bRequest;
    uint16_t wValue = le16toh(ctrl->wValue);
    uint16_t wLength = le16toh(ctrl->wLength);
    bool dir_in = (type & USB_DIR_IN) != 0;
    uint8_t dummy[256];

    fprintf(stderr, "[ffs] SETUP type=0x%02x req=0x%02x wValue=0x%04x wIndex=0x%04x wLength=%u\n",
            type, req, wValue, le16toh(ctrl->wIndex), wLength);

    if (req == USB_REQ_GET_DESCRIPTOR && dir_in) {
        uint8_t dtype = (uint8_t)(wValue >> 8);
        if (dtype == HID_DT_REPORT) {
            size_t n = sizeof(k_report_desc);
            if (n > wLength) n = wLength;
            fprintf(stderr, "[ffs]   -> GET report desc, write %zu\n", n);
            write_full(h->ep0_fd, k_report_desc, n);
            return;
        }
        if (dtype == HID_DT_HID) {
            struct hid_class_desc hid = make_hid_desc();
            size_t n = sizeof(hid);
            if (n > wLength) n = wLength;
            fprintf(stderr, "[ffs]   -> GET HID desc, write %zu\n", n);
            write_full(h->ep0_fd, (uint8_t *)&hid, n);
            return;
        }
    }

    if ((type & USB_TYPE_MASK) == USB_TYPE_CLASS) {
        switch (req) {
            case HID_REQ_GET_IDLE:
            case HID_REQ_GET_PROTOCOL: {
                uint8_t v = 0;
                write_full(h->ep0_fd, &v, 1);
                return;
            }
            default:
                break; /* SET_IDLE/SET_PROTOCOL/SET_REPORT 等走下方默认 ACK */
        }
    }

    /* 默认：按方向完成 status，ACK 掉。OUT 带数据则先读走。 */
    fprintf(stderr, "[ffs]   -> default ack (dir_in=%d)\n", dir_in);
    if (dir_in) {
        write_full(h->ep0_fd, dummy, 0);
    } else {
        size_t want = wLength;
        if (want > sizeof(dummy)) want = sizeof(dummy);
        ssize_t r = read(h->ep0_fd, dummy, want);
        (void)r;
    }
}

static bool process_ep0(ffs_hid_t *h) {
    struct usb_functionfs_event events[4];
    ssize_t n = read(h->ep0_fd, events, sizeof(events));
    if (n < 0) {
        if (errno == EINTR || errno == EAGAIN) return true;
        perror("read(ep0)");
        return false;
    }
    size_t count = (size_t)n / sizeof(events[0]);
    for (size_t i = 0; i < count; i++) {
        fprintf(stderr, "[ffs] ep0 event type=%d (0=BIND 1=UNBIND 2=ENABLE 3=DISABLE 4=SETUP)\n",
                events[i].type);
        switch (events[i].type) {
            case FUNCTIONFS_ENABLE:
                h->enabled = true;
                if (h->ep_in_fd < 0) {
                    if (!open_eps(h)) {
                        h->enabled = false;
                        break;
                    }
                }
                if (h->on_state) h->on_state(true, h->state_ctx);
                if (h->on_bus) h->on_bus(0, h->bus_ctx);
                break;
            case FUNCTIONFS_DISABLE:
            case FUNCTIONFS_UNBIND:
                h->enabled = false;
                close_eps(h);
                if (h->on_state) h->on_state(false, h->state_ctx);
                if (h->on_bus) h->on_bus(1, h->bus_ctx);
                break;
            case FUNCTIONFS_SETUP:
                handle_setup(h, &events[i].u.setup);
                break;
            case FUNCTIONFS_SUSPEND:
                if (h->on_bus) h->on_bus(2, h->bus_ctx);
                break;
            case FUNCTIONFS_RESUME:
                if (h->on_bus) h->on_bus(3, h->bus_ctx);
                break;
            case FUNCTIONFS_BIND:
            default:
                break;
        }
    }
    return true;
}

/* 数据端点读线程：functionfs 的 ep 文件没有 .poll，对它 poll 会永远“就绪”，
 * 因此只能在独立线程里阻塞 read，绝不能和 ep0 control 处理混在一个 poll 里
 * （否则会卡死 ep0，HID 枚举的 GET_DESCRIPTOR(report) 永远得不到应答）。 */
static void *reader_fn(void *arg) {
    ffs_hid_t *h = (ffs_hid_t *)arg;
    while (!*h->stop) {
        int fd = h->ep_out_fd;
        if (!h->enabled || fd < 0) {
            usleep(20000);
            continue;
        }
        uint8_t report[HID_REPORT_SIZE];
        ssize_t r = read(fd, report, sizeof(report));
        if (r > 0) {
            if ((size_t)r < HID_REPORT_SIZE) {
                memset(report + r, 0, HID_REPORT_SIZE - (size_t)r);
            }
            if (h->on_report) h->on_report(report, h->report_ctx);
        } else {
            /* DISABLE 关 fd / EINTR / 断开：稍等重试，由 ep0 线程恢复状态 */
            usleep(20000);
        }
    }
    return NULL;
}

bool ffs_hid_run(ffs_hid_t *h, volatile sig_atomic_t *stop) {
    h->stop = stop;
    /* reader 线程跑整个 CTAP 协议栈（含 micro-ecc），48KB 栈（musl 默认 128KB 太肥） */
    {
        extern int aio_thread_create(pthread_t *, void *(*)(void *), void *, size_t);
        if (aio_thread_create(&h->reader, reader_fn, h, 48 * 1024) != 0) {
            perror("create reader thread");
            return false;
        }
    }

    /* ep0 线程：只 poll/处理 control（BIND/ENABLE/DISABLE/SETUP） */
    while (!*stop) {
        struct pollfd pfd = {.fd = h->ep0_fd, .events = POLLIN};
        int pr = poll(&pfd, 1, 500);
        if (pr < 0) {
            if (errno == EINTR) continue;
            perror("poll(ep0)");
            break;
        }
        if (pr == 0) continue;
        if (pfd.revents & POLLIN) {
            if (!process_ep0(h)) break;
        }
    }

    /* 关掉数据端点，打断可能阻塞在 read(ep_out)/write(ep_in) 的 reader，使其能看到
     * *stop 并退出，否则插拔前 join 会一直卡住。 */
    close_eps(h);
    pthread_join(h->reader, NULL);
    return true;
}

void ffs_hid_close(ffs_hid_t *h) {
    close_eps(h);
    if (h->ep0_fd >= 0) {
        close(h->ep0_fd);
        h->ep0_fd = -1;
    }
}
