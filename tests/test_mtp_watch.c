// SPDX-License-Identifier: GPL-3.0-or-later
/* Real inotify, MTP session operations and FunctionFS disable, with pipes for endpoints. */
#include "buildconf.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "mtp.h"
#include "mtp_constant.h"
#include "mtp_operations.h"
#include "inotify.h"
#include "usb_gadget_fct.h"

extern mtp_ctx *mtp_context;
extern int mtp_module_create_io_thread(pthread_t *thread, void *arg);
static int interrupt_fd, interrupt_reader, control_fd, bulk_fd;
static sem_t writing, reading;
static int flushes, flush_error;

/* The unread end of the pipe models packets still in the controller FIFO. */
int __wrap_ioctl(int fd, unsigned long cmd, ...)
{
    assert(fd == interrupt_fd && cmd == FUNCTIONFS_FIFO_FLUSH);
    assert(mtp_context->inotify_fd == -1 && mtp_context->session_id == 41);
    assert(fcntl(fd, F_GETFL) & O_NONBLOCK);
    if (flush_error) {
        errno = flush_error;
        flush_error = 0;
        return -1;
    }
    ++flushes;
    int flags = fcntl(interrupt_reader, F_GETFL);
    assert(flags >= 0 && !fcntl(interrupt_reader, F_SETFL, flags | O_NONBLOCK));
    char buf[4096];
    while (read(interrupt_reader, buf, sizeof(buf)) > 0) {}
    assert(errno == EAGAIN);
    assert(!fcntl(interrupt_reader, F_SETFL, flags));
    return 0;
}

ssize_t __real_write(int, const void *, size_t);
ssize_t __wrap_write(int fd, const void *buf, size_t size)
{
    if (fd == interrupt_fd) sem_post(&writing);
    return __real_write(fd, buf, size);
}

ssize_t __real_read(int, void *, size_t);
ssize_t __wrap_read(int fd, void *buf, size_t size)
{
    if (fd == bulk_fd) sem_post(&reading);
    ssize_t n = __real_read(fd, buf, size);
    if (fd == control_fd && n > 0) shutdown_requested = 1; /* One ep0 iteration. */
    return n;
}

static void noop(int sig) { (void)sig; }

static void open_session(mtp_ctx *ctx, char *dir, uint32_t session)
{
    struct { MTP_PACKET_HEADER header; uint32_t id; } req = {.id = session};
    uint32_t param = 0;
    int len = sizeof(req), size = 0;
    assert(mtp_op_OpenSession(ctx, &req.header, &len, &param, &size) == MTP_RESPONSE_OK);
    assert(mtp_op_OpenSession(ctx, &req.header, &len, &param, &size) == MTP_RESPONSE_SESSION_ALREADY_OPEN);
    assert(param == session && ctx->inotify_fd >= 0);
    /* Two exported volumes can share a watch descriptor. */
    for (int i = 0; i < 2; ++i) {
        fs_entry *root = get_entry_by_handle_and_storageid(ctx->fs_db, 0, ctx->storages[i].storage_id);
        assert(root);
        root->watch_descriptor = inotify_handler_addwatch(ctx, dir);
        assert(root->watch_descriptor >= 0);
    }
}

static void expect_events(int fd, uint32_t session, uint16_t code)
{
    struct { MTP_PACKET_HEADER header; uint32_t handle; } evt;
    uint32_t previous = 0;
    for (int i = 0; i < 2; ++i) {
        assert(read(fd, &evt, sizeof(evt)) == sizeof(evt));
        assert(evt.header.code == code && evt.header.tx_id == session);
        assert(evt.handle && evt.handle != previous);
        previous = evt.handle;
    }
}

enum end { CLOSE, DISABLE, EXIT };
enum consumer { DRAIN, BLOCKED, UNREAD, UNREAD_SAME_ID, DISCONNECT_ON_CLOSE };

static void trial(char *dir, enum end how, enum consumer mode)
{
    int irq[2], bulk[2], ep0[2];
    assert(!pipe(irq) && !pipe(bulk) && !pipe(ep0));
    interrupt_fd = irq[1];
    interrupt_reader = irq[0];
    flushes = 0;
    flush_error = mode == UNREAD_SAME_ID ? EINTR : mode == DISCONNECT_ON_CLOSE ? EAGAIN : 0;
    control_fd = ep0[0];
    bulk_fd = bulk[0];
    sem_init(&writing, 0, 0);
    sem_init(&reading, 0, 0);
    usb_gadget *g = calloc(1, sizeof(*g));
    assert(g);
    g->usb_ffs_config = calloc(1, sizeof(*g->usb_ffs_config));
    assert(g->usb_ffs_config);
    g->thread_not_started = 1;
    g->usb_device = control_fd;
    g->ep_handles[EP_DESCRIPTOR_OUT] = bulk_fd;
    g->ep_handles[EP_DESCRIPTOR_IN] = -1;
    g->ep_handles[EP_DESCRIPTOR_INT_IN] = interrupt_fd;
    mtp_ctx *ctx = mtp_context = mtp_init_responder();
    assert(ctx && mtp_add_storage(ctx, dir, "one", -1, -1, 0));
    assert(mtp_add_storage(ctx, dir, "two", -1, -1, 0));
    mtp_set_usb_handle(ctx, g, 512);
    open_session(ctx, dir, 41);
    char path[512];
    snprintf(path, sizeof(path), "%s/item", dir);
    int capacity = fcntl(irq[1], F_GETPIPE_SZ);
    char *padding = calloc(1, capacity);
    assert(capacity > 0 && padding);
    if (mode == BLOCKED) assert(__real_write(irq[1], padding, capacity) == capacity);
    struct pollfd pfd = {.fd = irq[0], .events = POLLIN};
    int drain = mode == DRAIN || mode == DISCONNECT_ON_CLOSE;
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(fd >= 0 && !sem_wait(&writing));
    if (drain) expect_events(irq[0], 41, MTP_EVENT_OBJECT_ADDED);
    if (mode == UNREAD || mode == UNREAD_SAME_ID)
        assert(poll(&pfd, 1, 1000) == 1 && (pfd.revents & POLLIN));
    assert(write(fd, "a", 1) == 1 && !close(fd));
    if (drain) expect_events(irq[0], 41, MTP_EVENT_OBJECT_INFO_CHANGED);
    assert(!unlink(path));
    if (drain) expect_events(irq[0], 41, MTP_EVENT_OBJECT_REMOVED);
    if (how == CLOSE) {
        assert(mtp_op_CloseSession(ctx, NULL, NULL, NULL, NULL) == MTP_RESPONSE_OK);
        assert(mtp_op_CloseSession(ctx, NULL, NULL, NULL, NULL) == MTP_RESPONSE_SESSION_NOT_OPEN);
    } else {
        ctx->rdbuffer = malloc(ctx->usb_rd_buffer_max_size);
        assert(ctx->rdbuffer && !mtp_module_create_io_thread(&g->thread, g));
        g->thread_not_started = 0;
        assert(!sem_wait(&reading));
        if (how == DISABLE) {
            struct usb_functionfs_event ev = {.type = FUNCTIONFS_DISABLE};
            assert(write(ep0[1], &ev, sizeof(ev)) == sizeof(ev));
            handle_ffs_ep0(g);
            shutdown_requested = 0;
            assert(g->thread_not_started);
            g->stop = 0; /* Simulate the following FUNCTIONFS_ENABLE. */
        } else {
            deinit_usb_mtp_gadget(g);
            g = NULL;
        }
    }
    assert(ctx->inotify_fd == -1 && !ctx->fs_db);
    assert(!ctx->cancel_req && !ctx->transferring_file_data);
    if (mode == BLOCKED && how != CLOSE) assert(read(irq[0], padding, capacity) == capacity);
    assert(poll(&pfd, 1, 20) >= 0 && !(pfd.revents & POLLIN));
    assert(!flush_error && flushes == (how == CLOSE && mode != DISCONNECT_ON_CLOSE));
    if (g) {
        assert(!(fcntl(irq[1], F_GETFL) & O_NONBLOCK));
        uint32_t session = mode == UNREAD_SAME_ID ? 41 : 42;
        open_session(ctx, dir, session);
        assert(!poll(&pfd, 1, 20));
        fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
        assert(fd >= 0 && !close(fd));
        expect_events(irq[0], session, MTP_EVENT_OBJECT_ADDED);
        assert(!unlink(path));
        expect_events(irq[0], session, MTP_EVENT_OBJECT_REMOVED);
        deinit_usb_mtp_gadget(g);
    }
    mtp_deinit_responder(ctx);
    mtp_context = NULL;
    free(padding);
    close(irq[0]);
    close(bulk[1]);
    close(ep0[1]);
    sem_destroy(&reading);
    sem_destroy(&writing);
    printf("PASS exit=%d consumer=%d flushes=%d\n", how, mode, flushes);
}

int main(void)
{
    struct sigaction action = {.sa_handler = noop};
    assert(!sigaction(SIGUSR1, &action, NULL));
    alarm(20);
    char dir[] = "/tmp/epass-watch-XXXXXX";
    assert(mkdtemp(dir));
    trial(dir, CLOSE, UNREAD);
    trial(dir, CLOSE, UNREAD_SAME_ID);
    trial(dir, CLOSE, DISCONNECT_ON_CLOSE);
    for (int how = CLOSE; how <= EXIT; ++how)
        for (int mode = DRAIN; mode <= BLOCKED; ++mode)
            trial(dir, how, mode);
    assert(!rmdir(dir));
    return 0;
}
