#ifndef FIDO_UI_IF_H
#define FIDO_UI_IF_H

#include <stdint.h>

/* 协议层在等待用户确认期间，周期性调用它向主机发 CTAPHID_KEEPALIVE */
typedef void (*fido_keepalive_fn)(void *ctx, uint8_t status);
#define FIDO_KA_PROCESSING 1
#define FIDO_KA_UPNEEDED 2

/* request_presence 返回值 */
#define FIDO_UP_CONFIRMED 1
#define FIDO_UP_DENIED 0
#define FIDO_UP_TIMEOUT (-1)

/* 协议层用它请求“用户在场”确认（按按钮）。实现见 ui.c。
 * rp/user 仅用于屏幕显示，可为 NULL。
 * 等待期间实现应每 ~100ms 调用 keepalive(keepalive_ctx, FIDO_KA_UPNEEDED)。 */
typedef struct fido_ui {
    int (*request_presence)(void *ctx, const char *rp, const char *user,
                            fido_keepalive_fn keepalive, void *keepalive_ctx);
    void *ctx;
} fido_ui_t;

#endif
