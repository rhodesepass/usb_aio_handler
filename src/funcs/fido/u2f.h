#ifndef FIDO_U2F_H
#define FIDO_U2F_H

#include "fido_ui.h"

#include <stddef.h>
#include <stdint.h>

/* 处理一条 U2F APDU（CTAPHID_MSG 载荷），返回带 SW1SW2 的响应。 */
size_t u2f_handle(const uint8_t *req, size_t len, uint8_t *resp, size_t cap, const fido_ui_t *ui,
                  fido_keepalive_fn ka, void *ka_ctx);

#endif
