/* Exercise the production upload handlers over pipes, without a USB gadget. */
#include "responder.c"
#include <assert.h>

static responder_runtime_t rt;

/* Link only into the pipe harness. Force precise interleavings that are
 * otherwise too short to reproduce reliably from the Python process. */
int __real_renameat2(int, const char *, int, const char *, unsigned);
int __wrap_renameat2(int dir, const char *from, int out, const char *to, unsigned flags) {
    assert(flags == RENAME_NOREPLACE || flags == RENAME_EXCHANGE);
    const bool publishing = !strncmp(from, ".epass-usb-", 11);
    const bool reserving = !strncmp(to, ".epass-saved-", 13);
    if (!faccessat(dir, "watch-name", F_OK, 0))
        assert(publishing && flags == RENAME_EXCHANGE && !faccessat(dir, "target", F_OK, 0));
    if ((publishing && !faccessat(dir, "move-publish", F_OK, 0)) ||
        (reserving && !faccessat(dir, "move-reserve", F_OK, 0))) {
        if (publishing) assert(!unlinkat(dir, "move-publish", 0));
        assert(!renameat(dir, "../folder", dir, "../moved"));
        assert(!mkdirat(dir, "../folder", 0700));
    }
    if (!strcmp(from, "target") && !faccessat(dir, "race-before", F_OK, 0))
        assert(!renameat(dir, "race-before", dir, from));
    if (publishing) {
        if (!faccessat(dir, "race-during", F_OK, 0))
            assert(!renameat(dir, "race-during", dir, to));
        if (!faccessat(dir, "fail-publish", F_OK, 0)) {
            errno = EIO;
            return -1;
        }
    }
    int rc = __real_renameat2(dir, from, out, to, flags);
    if (!rc && publishing && !faccessat(dir, "replace-after", F_OK, 0))
        assert(!renameat(dir, "replace-after", dir, to));
    return rc;
}

int main(int argc, char **argv) {
    rt.ep0_fd = argc == 2 ? atoi(argv[1]) : -1;
    rt.ep_in_fd = STDOUT_FILENO;
    rt.ep_out_fd = STDIN_FILENO;
    assert(usb_responder_file_ops_init(&rt.files));
    usb_responder_frame_t in;
    while (read_frame_buffered(&rt, &in)) {
        assert(in.header.type == USB_RESPONDER_MSG_HELLO ||
               (in.header.type >= 10 && in.header.type <= 12) ||
               in.header.type == USB_RESPONDER_MSG_FILE_DELETE ||
               in.header.type == USB_RESPONDER_MSG_FILE_MKDIR ||
               in.header.type == USB_RESPONDER_MSG_FILE_RENAME ||
               (in.header.type >= 40 && in.header.type <= 43));
        assert(handle_frame(&rt, &in));
        usb_responder_protocol_frame_free(&in);
    }
    /* A broken OUT pipe can precede DISABLE. Check before shutdown, which
     * would otherwise hide any uploads left over for the next connection. */
    close_eps(&rt);
    pthread_mutex_lock(&rt.files.lock);
    for (size_t i = 0; i < USB_RESPONDER_MAX_UPLOAD_SESSIONS; ++i)
        assert(!rt.files.sessions[i].used);
    pthread_mutex_unlock(&rt.files.lock);
    usb_responder_file_ops_shutdown(&rt.files);
    free(rt.rx_buf);
    return 0;
}
