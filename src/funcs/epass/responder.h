#ifndef USB_RESPONDER_RESPONDER_H
#define USB_RESPONDER_RESPONDER_H

#include <signal.h>
#include <stdbool.h>
#include <stdint.h>

typedef enum {
    USB_RESP_EVT_ENABLE = 0,
    USB_RESP_EVT_DISABLE,
    USB_RESP_EVT_SUSPEND,
    USB_RESP_EVT_RESUME,
} usb_responder_event_t;

typedef struct usb_responder_config {
    const char* ffs_mount;
    uint32_t default_timeout_ms;
    uint32_t max_stdout;
    uint32_t max_stderr;
    bool verbose;
    /* usb_aio_handler 集成：外部停止标志 + 总线事件外送（均可为 NULL） */
    volatile sig_atomic_t* stop;
    void (*on_event)(void* ctx, usb_responder_event_t evt);
    /* 描述符已写入、ffs 就绪时回调一次（调用方据此才能安全 bind UDC） */
    void (*on_ready)(void* ctx);
    void* event_ctx;
} usb_responder_config_t;

bool usb_responder_run(const usb_responder_config_t* config);

#endif
