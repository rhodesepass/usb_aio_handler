#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef enum {
    USB_FUNC_GREETER = 0,
    USB_FUNC_MTP,
    USB_FUNC_EPASS,
    USB_FUNC_FIDO,
    USB_FUNC_BLE,
    USB_FUNC_COUNT,
} usb_func_id_t;

typedef enum {
    UF_EVT_ENABLE = 0,
    UF_EVT_DISABLE,
    UF_EVT_SUSPEND,
    UF_EVT_RESUME,
    UF_EVT_FATAL,
} usb_func_event_t;

/* 模块线程 -> manager 的事件通道。gen 由 manager 每次 start 递增，
 * 用于丢弃已 stop 模块的迟到事件（模块线程 join 前可能还在发）。 */
typedef struct uf_event_sink {
    void (*emit)(struct uf_event_sink *sink, usb_func_event_t evt);
    void *priv;
    uint32_t gen;
    usb_func_id_t id;
} uf_event_sink_t;

typedef struct usb_func_ops {
    const char *name;
    const char *ffs_instance;
    const char *ffs_mount;
    const char *product;  /* USB product 字符串；NULL = 默认 "Electric Pass" */
    uint16_t id_product;
    bool needs_os_desc; /* 仅 epass：WinUSB 自动绑定要 MS OS 描述符 */
    int (*pre_start)(void);                 /* 可选，mount ffs 之前 */
    int (*start)(uf_event_sink_t *sink);    /* ffs 已 mount：open ep0、写描述符、起线程 */
    void (*stop)(void);                     /* 幂等；调用前 manager 已解绑 UDC */
} usb_func_ops_t;

/* NULL = 该功能未编入 */
extern const usb_func_ops_t *usb_func_table[USB_FUNC_COUNT];

const usb_func_ops_t *usb_func_by_name(const char *name, usb_func_id_t *out_id);
