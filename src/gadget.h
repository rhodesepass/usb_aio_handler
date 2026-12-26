#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    const char *ffs_instance;
    const char *ffs_mount;
    const char *product; /* NULL = 默认 "Electric Pass" */
    uint16_t id_product;
    bool os_desc;
    bool bluetooth;
} gadget_func_cfg_t;

int  gadget_init(void);      /* configfs 挂载 + 清残留 + g1 骨架 */
int  gadget_prepare(const gadget_func_cfg_t *c); /* 拆旧 function、建新 ffs 并 mount，不绑 UDC */
int  gadget_bind_udc(void);
int  gadget_frame_number(void); /* -1 if unavailable */
void gadget_unbind_udc(void);
void gadget_teardown_all(void);
int gadget_cleanup_display(void);
