#pragma once
//
// drm_app_neo IPC 客户端（UIX 会话子集）。
// 协议镜像自 drm_app_neo/src/apps/ipc_common.h 的 UIX 部分——两边必须保持同步。
//
#include <stdbool.h>
#include <stdint.h>

// uix_state_t（同 drm 侧定义）
enum {
    UIX_PENDING = 0,
    UIX_CONFIRMED = 1,
    UIX_DENIED = 2,
    UIX_CANCELLED = 3,
    UIX_TIMEOUT = 4,
    UIX_NOT_FOUND = 5,
};

// uix_usb_choice_t（同 drm 侧定义）
enum {
    UIX_USB_CHOICE_MTP = 0,
    UIX_USB_CHOICE_EPASS = 1,
    UIX_USB_CHOICE_FIDO = 2,
    UIX_USB_CHOICE_CHARGE_ONLY = 3,
    UIX_USB_CHOICE_COUNT,
};

#define UIX_USB_CURRENT_SHIFT     8
#define UIX_USB_SELECT_MANUAL     (1u << 16)
#define UIX_USB_SELECT_CONNECTED  (1u << 17)
#define UIX_USB_SELECT_BLE_FAILED (1u << 18)
#define UIX_USB_SELECT_PLUGINS    (1u << 19)
#define UIX_USB_SELECT_PLUGIN_FAILED (1u << 20)

typedef struct {
    int fd; // <0 = 未连接
} ui_ipc_client_t;

// 每次会话建一条连接（SEQPACKET，一问一答）。返回 0 成功。
int ui_ipc_connect(ui_ipc_client_t *c);
void ui_ipc_disconnect(ui_ipc_client_t *c);

// 返回 0 且 *session_id 有效；-2 = STATE_CONFLICT（已有弹窗）；其他负值 = 通信失败。
int ui_ipc_usb_select_start(ui_ipc_client_t *c, uint32_t func_mask, uint32_t timeout_ms,
                            uint32_t *session_id);
int ui_ipc_confirm_start(ui_ipc_client_t *c, const char *title, const char *desc,
                         uint32_t timeout_ms, uint32_t *session_id);
// 返回 0 且填 state/choice（state 含 UIX_NOT_FOUND）；负值 = 通信失败。
int ui_ipc_session_poll(ui_ipc_client_t *c, uint32_t session_id,
                        uint32_t *state, uint32_t *choice);
int ui_ipc_session_cancel(ui_ipc_client_t *c, uint32_t session_id);
