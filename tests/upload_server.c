/* Exercise the production upload handlers over pipes, without a USB gadget. */
#include "responder.c"
#include <assert.h>

static responder_runtime_t rt;

int main(void) {
    rt.ep_in_fd = STDOUT_FILENO;
    rt.ep_out_fd = STDIN_FILENO;
    assert(usb_responder_file_ops_init(&rt.files));
    usb_responder_frame_t in;
    while (read_frame_buffered(&rt, &in)) {
        assert(in.header.type == USB_RESPONDER_MSG_HELLO ||
               (in.header.type >= 10 && in.header.type <= 12) ||
               (in.header.type >= 40 && in.header.type <= 43));
        assert(handle_frame(&rt, &in));
        usb_responder_protocol_frame_free(&in);
    }
    usb_responder_file_ops_shutdown(&rt.files);
    free(rt.rx_buf);
    return 0;
}
