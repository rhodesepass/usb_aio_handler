/* Exercise the production upload handlers over pipes, without a USB gadget. */
#include "responder.c"
#include <assert.h>

static responder_runtime_t rt;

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
