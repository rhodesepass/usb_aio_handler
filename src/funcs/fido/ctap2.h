#ifndef FIDO_CTAP2_H
#define FIDO_CTAP2_H

#include "fido_ui.h"

#include <stddef.h>
#include <stdint.h>

/* CTAP2 命令字节 */
#define CTAP2_CMD_MAKE_CREDENTIAL 0x01
#define CTAP2_CMD_GET_ASSERTION 0x02
#define CTAP2_CMD_GET_INFO 0x04
#define CTAP2_CMD_CLIENT_PIN 0x06
#define CTAP2_CMD_RESET 0x07
#define CTAP2_CMD_GET_NEXT_ASSERTION 0x08

/* CTAP2 状态码（响应首字节） */
#define CTAP2_OK 0x00
#define CTAP1_ERR_INVALID_COMMAND 0x01
#define CTAP2_ERR_INVALID_CBOR 0x12
#define CTAP2_ERR_MISSING_PARAMETER 0x14
#define CTAP2_ERR_UNSUPPORTED_ALGORITHM 0x26
#define CTAP2_ERR_OPERATION_DENIED 0x27
#define CTAP2_ERR_UNSUPPORTED_OPTION 0x2B
#define CTAP2_ERR_INVALID_OPTION 0x2C
#define CTAP2_ERR_KEEPALIVE_CANCEL 0x2D
#define CTAP2_ERR_NO_CREDENTIALS 0x2E
#define CTAP2_ERR_USER_ACTION_TIMEOUT 0x2F
#define CTAP2_ERR_OTHER 0x7F

/* 处理一条 CTAP2 请求（req[0]=命令，其后为 CBOR）。
 * 返回响应总长（resp[0]=状态码，其后为 CBOR）。 */
size_t ctap2_handle(const uint8_t *req, size_t len, uint8_t *resp, size_t cap,
                    const fido_ui_t *ui, fido_keepalive_fn ka, void *ka_ctx);

#endif
