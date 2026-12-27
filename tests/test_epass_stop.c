/* Run the real APP responder and command executor. Model the FunctionFS
 * window after UDC unbind, before the responder consumes DISABLE on ep0. */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "epass_module.c"

static int ep[3][2], flags[3], late[2], entered[2], resume[2];
static atomic_bool disabled;

static int ffs_open(const char *path, int mode) {
    int i;
    assert(sscanf(path, "/dev/ffs-epass/ep%d", &i) == 1 && i >= 0 && i < 3);
    flags[i] = mode;
    assert(fcntl(ep[i][0], F_SETFD, mode & O_CLOEXEC ? FD_CLOEXEC : 0) == 0);
    assert(fcntl(ep[i][0], F_SETFL, mode & O_NONBLOCK) == 0);
    return ep[i][0];
}

static ssize_t disabled_io(int fd, char op) {
    /* ffs_epfile_wait_ep would wait for the next bind, blocking stop(). */
    assert((fcntl(fd, F_GETFL) & O_NONBLOCK) && "blocked in ffs_epfile_wait_ep");
    assert(write(late[1], &op, 1) == 1);
    errno = EAGAIN;
    return -1;
}

static ssize_t ffs_read(int fd, void *buf, size_t len) {
    if (fd == ep[2][0] && disabled) return disabled_io(fd, 'R');
    return read(fd, buf, len);
}

static ssize_t ffs_write(int fd, const void *buf, size_t len) {
    if (fd == ep[1][0] && disabled) return disabled_io(fd, 'W');
    return write(fd, buf, len);
}

#define open ffs_open
#define read ffs_read
#include "responder.c"
#undef read
#undef open
#define write ffs_write
#include "io_utils.c"
#undef write

static void emit(uf_event_sink_t *sink, usb_func_event_t evt) {
    (void)sink;
    assert(evt != UF_EVT_FATAL);
}

static void command(char *text) {
    usb_responder_command_request_t req = {.command = text, .timeout_ms = 3000};
    usb_responder_frame_t frame = {.header.type = USB_RESPONDER_MSG_COMMAND_EXEC,
                                   .header.request_id = 42};
    size_t n;
    assert(usb_responder_protocol_encode_command_request(&req, &frame.payload, &n));
    frame.header.payload_len = n;
    assert(usb_responder_protocol_write_frame(ep[2][1], &frame));
    usb_responder_protocol_frame_free(&frame);
}

static void normal_reply(void) {
    usb_responder_frame_t frame;
    usb_responder_command_result_t result;
    command("printf ok");
    assert(usb_responder_protocol_read_frame(ep[1][1], 1024, &frame));
    assert(frame.header.type == USB_RESPONDER_MSG_COMMAND_RESULT && frame.header.request_id == 42);
    assert(usb_responder_protocol_decode_command_result(frame.payload, frame.header.payload_len, &result));
    assert(result.exit_code == 0 && !result.timed_out && !result.stderr_size);
    assert(result.stdout_size == 2 && !memcmp(result.stdout_data, "ok", 2));
    usb_responder_protocol_command_result_free(&result);
    usb_responder_protocol_frame_free(&frame);
}

static void *resume_after_stop(void *unused) {
    (void)unused;
    while (!E.stop) usleep(500);
    assert(write(resume[1], "x\n", 2) == 2);
    return NULL;
}

enum scenario { LATE_REPLY, STOP_DURING_EXEC, LATE_READ };

static void run(enum scenario scenario) {
    uf_event_sink_t sink = {.emit = emit};
    struct usb_functionfs_event event = {.type = FUNCTIONFS_ENABLE};
    pthread_t helper;
    char c;
    disabled = false;
    for (int i = 0; i < 3; ++i)
        assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ep[i]) == 0);
    assert(epass_ops.start(&sink) == 0);
    assert(write(ep[0][1], &event, sizeof(event)) == sizeof(event));
    normal_reply();

    if (scenario == LATE_READ) {
        disabled = true;
        assert(write(ep[2][1], "!", 1) == 1);
        assert(read(late[0], &c, 1) == 1 && c == 'R');
    } else {
        /* Synchronize with the shell via inherited test pipes, without
         * relying on a particular command duration or scheduler timing. */
        char cmd[128];
        snprintf(cmd, sizeof(cmd), "printf x >/proc/self/fd/%d; read x </proc/self/fd/%d; printf done",
                 entered[1], resume[0]);
        command(cmd);
        assert(read(entered[0], &c, 1) == 1 && c == 'x');
        disabled = true;
        if (scenario == LATE_REPLY) {
            assert(write(resume[1], "x\n", 2) == 2);
            assert(read(late[0], &c, 1) == 1 && c == 'W');
        } else {
            assert(pthread_create(&helper, NULL, resume_after_stop, NULL) == 0);
        }
    }
    event.type = FUNCTIONFS_DISABLE;
    assert(write(ep[0][1], &event, sizeof(event)) == sizeof(event));
    epass_ops.stop();
    if (scenario == STOP_DURING_EXEC) assert(pthread_join(helper, NULL) == 0);
    struct pollfd pfd = {.fd = late[0], .events = POLLIN};
    assert(poll(&pfd, 1, 0) == 0); /* no retry or stale command result */
    for (int i = 0; i < 3; ++i) {
        assert(flags[i] & O_CLOEXEC);
        assert(fcntl(ep[i][0], F_GETFD) == -1 && errno == EBADF);
        close(ep[i][1]);
    }
}

int main(void) {
    alarm(30);
    assert(pipe2(late, O_CLOEXEC) == 0 && pipe(entered) == 0 && pipe(resume) == 0);
    for (int i = 0; i < 3; ++i) {
        run(LATE_REPLY);
        run(STOP_DURING_EXEC);
        run(LATE_READ);
    }
    for (int i = 0; i < 2; ++i) {
        close(late[i]);
        close(entered[i]);
        close(resume[i]);
    }
    puts("APP exec and unbind/stop: PASS");
    return 0;
}
