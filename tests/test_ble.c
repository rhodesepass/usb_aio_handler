/* Exercise the actual descriptor writer, worker threads and shutdown path.
 * Only the four FunctionFS files and the BMC device are simulated. */
#include <assert.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/usb/functionfs.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

static int fake_open(const char *, int);
static int fake_ioctl(int, unsigned long, ...);
static ssize_t fake_read(int, void *, size_t);
static ssize_t fake_write(int, const void *, size_t);
#define open fake_open
#define ioctl fake_ioctl
#define read fake_read
#define write fake_write
#include "../src/funcs/ble/ble_module.c"
#undef open
#undef ioctl
#undef read
#undef write
#include <stdarg.h>

enum { HCI = EP_COUNT, NOTIFY, CHANNELS };
static int fds[CHANNELS][2];
static unsigned maxpacket;
static bool compat, deny_open, deny_compat;
static atomic_int opened, pulls, compat_calls, zlp, busy, stalls;

static int fake_open(const char *path, int flags) {
    assert((flags & (O_RDWR | O_CLOEXEC)) == (O_RDWR | O_CLOEXEC));
    if (!strcmp(path, BMC_HCI_PATH)) {
        ++opened;
        if (deny_open) {
            errno = EBUSY;
            return -1;
        }
        return fds[HCI][0];
    }
    int idx = -1;
    assert(sscanf(path, "/dev/ffs-ble/ep%d", &idx) == 1 && idx >= 0 && idx < EP_COUNT);
    assert(flags & O_NONBLOCK);
    return fds[idx][0];
}

static int fake_ioctl(int fd, unsigned long req, ...) {
    va_list args;
    va_start(args, req);
    int rc = 0;
    if (fd == fds[ACL_OUT][0]) {
        assert(req == FUNCTIONFS_ENDPOINT_DESC);
        va_arg(args, struct usb_endpoint_descriptor *)->wMaxPacketSize = htole16(maxpacket);
    } else if (fd == fds[ACL_IN][0]) {
        assert(req == _IOW('g', 134, __u32) && *va_arg(args, uint32_t *) == 1);
        ++zlp;
    } else {
        assert(fd == fds[HCI][0] && req == _IO('H', 1) && !va_arg(args, int));
        assert(compat && !pulls);
        ++compat_calls;
        if (deny_compat) {
            errno = EOPNOTSUPP;
            rc = -1;
        }
    }
    va_end(args);
    return rc;
}

static ssize_t fake_read(int fd, void *buf, size_t n) {
    if (fd == fds[HCI][0]) {
        assert(compat_calls == (int)compat);
        ++pulls;
        return recv(fd, buf, n, MSG_DONTWAIT);
    }
    if (fd == fds[ACL_OUT][0]) {
        assert(n == maxpacket);
        ssize_t count = read(fd, buf, n);
        if (count == 0) {
            errno = ESHUTDOWN;
            return -1;
        }
        return count;
    }
    if (fd == fds[CONTROL][0] && !n) {
        ++stalls;
        errno = EL2HLT;
        return -1;
    }
    return read(fd, buf, n);
}

static ssize_t fake_write(int fd, const void *buf, size_t n) {
    if (fd == fds[HCI][0]) {
        assert(compat_calls == (int)compat);
        if (busy) {
            --busy;
            errno = EAGAIN;
            return -1;
        }
    }
    return write(fd, buf, n);
}

static void emit(uf_event_sink_t *sink, usb_func_event_t event) {
    assert(sink->id == USB_FUNC_COUNT);
    assert(write(fds[NOTIFY][0], &event, sizeof(event)) == sizeof(event));
}

static void send_packet(int channel, const void *bytes, size_t n) {
    assert(write(fds[channel][1], bytes, n) == (ssize_t)n);
}

static void expect_packet(int channel, const void *data, size_t len) {
    uint8_t bytes[H4_MAX + 1];
    struct pollfd p = { .fd = fds[channel][1], .events = POLLIN };
    assert(poll(&p, 1, 2000) == 1);
    assert(read(p.fd, bytes, sizeof(bytes)) == (ssize_t)len);
    assert(!memcmp(bytes, data, len));
}

static void expect_event(usb_func_event_t event) {
    expect_packet(NOTIFY, &event, sizeof(event));
}

static void bus(uint8_t type) {
    struct usb_functionfs_event ev = { .type = type };
    send_packet(CONTROL, &ev, sizeof(ev));
}

static void command(uint8_t type, uint8_t request, const uint8_t *data, size_t len) {
    struct usb_functionfs_event ev = {
        .type = FUNCTIONFS_SETUP,
        .u.setup = { .bRequestType = type, .bRequest = request, .wLength = htole16(len) },
    };
    send_packet(CONTROL, &ev, sizeof(ev));
    if (!(type & USB_DIR_IN)) send_packet(CONTROL, data, len);
}

static void start(unsigned packet, bool use_compat) {
    maxpacket = packet;
    compat = use_compat;
    if (compat) assert(!setenv("EPASS_HCI_COMPAT", "1", 1));
    else assert(!unsetenv("EPASS_HCI_COMPAT"));
    opened = pulls = compat_calls = zlp = busy = stalls = 0;
    for (int i = 0; i < CHANNELS; ++i)
        assert(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, fds[i]));
    uf_event_sink_t sink = { .emit = emit, .id = USB_FUNC_COUNT };
    assert(!ble_ops.start(&sink));
    uint8_t expected[] = {
        3,0,0,0, 80,0,0,0, 0x43,0,0,0, 4,0,0,0, 4,0,0,0,
        9,4,0,0,3,0xe0,1,1,0, 7,5,0x81,3,64,0,1, 7,5,0x82,2,64,0,0, 7,5,2,2,64,0,0,
        9,4,0,0,3,0xe0,1,1,0, 7,5,0x81,3,64,0,1, 7,5,0x82,2,0,2,0, 7,5,2,2,0,2,0,
    };
    uint8_t strings[16] = { 2,0,0,0, 16 };
    expect_packet(CONTROL, expected, sizeof(expected));
    expect_packet(CONTROL, strings, sizeof(strings));
    assert(!opened);
    bus(FUNCTIONFS_BIND);
    bus(FUNCTIONFS_ENABLE);
}

static void stop(void) {
    /* Same ordering as manager: unbind first, then join and release all fds. */
    assert(!shutdown(fds[ACL_OUT][1], SHUT_RDWR));
    ble_ops.stop();
    ble_ops.stop();
    for (int i = 0; i < CHANNELS; ++i) {
        if (i == NOTIFY || (i == HCI && deny_open)) assert(!close(fds[i][0]));
        else assert(fcntl(fds[i][0], F_GETFD) == -1 && errno == EBADF);
        assert(!close(fds[i][1]));
    }
    deny_open = deny_compat = false;
}

static void transfer(unsigned packet, bool mode) {
    start(packet, mode);
    uint8_t reset[] = { 1, 3, 12, 0 };
    busy = 3;
    command(0x20, 0, reset + 1, 3); /* Host need not wait for the BMC to start. */
    expect_event(UF_EVT_ENABLE);
    expect_packet(HCI, reset, sizeof(reset));
    assert(opened == 1 && zlp == 1 && compat_calls == (int)mode && !busy);
    command(0xa0, 0, NULL, 4);
    command(0x21, 0xe0, reset + 1, 3);
    expect_packet(HCI, reset, sizeof(reset));
    assert(stalls == 1);
    uint8_t event[] = { 4, 0x0e, 4, 1, 3, 12, 0 };
    send_packet(HCI, event, sizeof(event));
    expect_packet(EVENT_IN, event + 1, sizeof(event) - 1);

    uint8_t acl[H4_MAX] = { 2, 1, 0x20 };
    for (unsigned i = 5; i < sizeof(acl); ++i) acl[i] = (uint8_t)i;
    unsigned sizes[] = { packet, 2 * packet, sizeof(acl) - 1 };
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(*sizes); ++i) {
        unsigned n = sizes[i];
        acl[3] = (uint8_t)(n - 4);
        acl[4] = (uint8_t)((n - 4) >> 8);
        for (unsigned j = 0; j < n; j += packet)
            send_packet(ACL_OUT, acl + 1 + j, n - j < packet ? n - j : packet);
        expect_packet(HCI, acl, n + 1);
        send_packet(HCI, acl, n + 1);
        expect_packet(ACL_IN, acl + 1, n);
    }
    uint8_t two[] = { 1,0x20,1,0,0xaa, 1,0x20,1,0,0xbb };
    send_packet(ACL_OUT, two, 2);
    send_packet(ACL_OUT, two + 2, sizeof(two) - 2);
    expect_packet(HCI, (uint8_t[]){ 2,1,0x20,1,0,0xaa }, 6);
    expect_packet(HCI, (uint8_t[]){ 2,1,0x20,1,0,0xbb }, 6);
    bus(FUNCTIONFS_SUSPEND);
    expect_event(UF_EVT_SUSPEND);
    int before = pulls;
    usleep(100000);
    assert(pulls > before);
    bus(FUNCTIONFS_RESUME);
    expect_event(UF_EVT_RESUME);
    bus(FUNCTIONFS_DISABLE);
    expect_event(UF_EVT_DISABLE);
    stop();
}

int main(void) {
    alarm(30);
    for (int i = 0; i < 3; ++i) {
        transfer(64, false);
        transfer(512, true);
    }
    deny_open = true;
    start(64, false);
    expect_event(UF_EVT_FATAL);
    assert(!pulls);
    stop();
    deny_compat = true;
    start(512, true);
    expect_event(UF_EVT_FATAL);
    assert(!pulls && compat_calls == 1);
    stop();
    start(64, false);
    expect_event(UF_EVT_ENABLE);
    send_packet(ACL_OUT, (uint8_t[]){ 1,0x20,1,4 }, 4);
    expect_event(UF_EVT_FATAL);
    stop();
    start(64, false);
    expect_event(UF_EVT_ENABLE);
    send_packet(HCI, (uint8_t[]){ 4, 0x0e, 4, 0 }, 4);
    expect_event(UF_EVT_FATAL);
    stop();
    start(64, false);
    expect_event(UF_EVT_ENABLE);
    command(0x20, 0, (uint8_t[]){ 3, 12, 1 }, 3);
    expect_event(UF_EVT_FATAL);
    stop();
    start(64, false);
    expect_event(UF_EVT_ENABLE);
    busy = 10000;
    command(0x20, 0, (uint8_t[]){ 3, 12, 0 }, 3);
    expect_event(UF_EVT_FATAL);
    stop();
    start(64, false);
    expect_event(UF_EVT_ENABLE);
    bus(FUNCTIONFS_ENABLE);
    expect_event(UF_EVT_DISABLE);
    stop();
    start(512, false);
    expect_event(UF_EVT_ENABLE);
    assert(!shutdown(fds[ACL_OUT][1], SHUT_RDWR));
    expect_event(UF_EVT_DISABLE);
    stop();
    start(512, false);
    expect_event(UF_EVT_ENABLE);
    stop(); /* Mode switch before FunctionFS reports disable. */
    transfer(512, false);
    puts("PASS: USB HCI descriptors, commands, events, ACL, lease, backpressure, errors and recovery");
    return 0;
}
