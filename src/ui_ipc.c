#include "ui_ipc.h"
#include "aio_log.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#ifndef DRM_IPC_SOCKET_PATH
#define DRM_IPC_SOCKET_PATH "/tmp/epass_drm_app.sock"
#endif
#define UIX_REPLY_TIMEOUT_MS 2000

/* 与 drm_app_neo ipc_common.h 的枚举值/结构布局逐字节一致 */
enum {
    IPC_REQ_UIX_CONFIRM_START = 16,
    IPC_REQ_UIX_USB_SELECT_START = 17,
    IPC_REQ_UIX_SESSION_POLL = 18,
    IPC_REQ_UIX_SESSION_CANCEL = 19,
};
enum { IPC_RESP_OK = 0, IPC_RESP_ERROR_STATE_CONFLICT = 4 };

#define UIX_TITLE_LEN 64
#define UIX_DESC_LEN 128

typedef struct {
    uint32_t type;
    union {
        struct {
            char title[UIX_TITLE_LEN];
            char desc[UIX_DESC_LEN];
            uint32_t timeout_ms;
        } confirm_start;
        struct {
            uint32_t func_mask;
            uint32_t timeout_ms;
        } usb_select_start;
        struct {
            uint32_t session_id;
        } session;
    };
} uix_req_t;

typedef struct {
    uint32_t type;
    union {
        struct { uint32_t session_id; } session_start;
        struct { uint32_t state; uint32_t choice; } session_poll;
    };
} uix_resp_t;

int ui_ipc_connect(ui_ipc_client_t *c) {
    /* 主界面暂停接收时，满的监听队列会使阻塞 connect 等待到下一次
     * accept。管理器还要响应 status 和处理拔线，不能在此等主界面。 */
    c->fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (c->fd < 0) return -1;
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    strncpy(addr.sun_path, DRM_IPC_SOCKET_PATH, sizeof(addr.sun_path) - 1);
    if (connect(c->fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        log_debug("ui_ipc: connect %s: %s", DRM_IPC_SOCKET_PATH, strerror(errno));
        close(c->fd);
        c->fd = -1;
        return -1;
    }
    return 0;
}

void ui_ipc_disconnect(ui_ipc_client_t *c) {
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
}

static int transact(ui_ipc_client_t *c, const uix_req_t *req, size_t req_len,
                    uix_resp_t *resp, size_t resp_len_expect) {
    if (c->fd < 0) return -1;
    if (send(c->fd, req, req_len, MSG_NOSIGNAL) != (ssize_t)req_len) {
        log_debug("ui_ipc: send: %s", strerror(errno));
        return -1;
    }
    /* 连接和发送都不等待。已入队的请求仍给主界面原有的应答时间。 */
    struct pollfd pfd = { .fd = c->fd, .events = POLLIN };
    int ready = poll(&pfd, 1, UIX_REPLY_TIMEOUT_MS);
    if (ready <= 0) {
        if (!ready) errno = ETIMEDOUT;
        log_debug("ui_ipc: poll: %s", strerror(errno));
        return -1;
    }
    memset(resp, 0, sizeof(*resp));
    ssize_t r = recv(c->fd, resp, sizeof(*resp), 0);
    if (r < (ssize_t)sizeof(uint32_t)) {
        log_debug("ui_ipc: recv: %s", strerror(errno));
        return -1;
    }
    if (resp->type == IPC_RESP_ERROR_STATE_CONFLICT) return -2;
    if (resp->type != IPC_RESP_OK) {
        log_info("ui_ipc: drm returned error %u", resp->type);
        return -3;
    }
    if ((size_t)r < resp_len_expect) {
        log_info("ui_ipc: short resp %zd < %zu", r, resp_len_expect);
        return -3;
    }
    return 0;
}

int ui_ipc_usb_select_start(ui_ipc_client_t *c, uint32_t func_mask, uint32_t timeout_ms,
                            uint32_t *session_id) {
    uix_req_t req = { .type = IPC_REQ_UIX_USB_SELECT_START };
    req.usb_select_start.func_mask = func_mask;
    req.usb_select_start.timeout_ms = timeout_ms;
    uix_resp_t resp;
    int rc = transact(c, &req, sizeof(uint32_t) + sizeof(req.usb_select_start),
                      &resp, sizeof(uint32_t) + sizeof(resp.session_start));
    if (rc == 0) *session_id = resp.session_start.session_id;
    return rc;
}

int ui_ipc_confirm_start(ui_ipc_client_t *c, const char *title, const char *desc,
                         uint32_t timeout_ms, uint32_t *session_id) {
    uix_req_t req = { .type = IPC_REQ_UIX_CONFIRM_START };
    snprintf(req.confirm_start.title, sizeof(req.confirm_start.title), "%s", title ? title : "");
    snprintf(req.confirm_start.desc, sizeof(req.confirm_start.desc), "%s", desc ? desc : "");
    req.confirm_start.timeout_ms = timeout_ms;
    uix_resp_t resp;
    int rc = transact(c, &req, sizeof(uint32_t) + sizeof(req.confirm_start),
                      &resp, sizeof(uint32_t) + sizeof(resp.session_start));
    if (rc == 0) *session_id = resp.session_start.session_id;
    return rc;
}

int ui_ipc_session_poll(ui_ipc_client_t *c, uint32_t session_id,
                        uint32_t *state, uint32_t *choice) {
    uix_req_t req = { .type = IPC_REQ_UIX_SESSION_POLL };
    req.session.session_id = session_id;
    uix_resp_t resp;
    int rc = transact(c, &req, sizeof(uint32_t) + sizeof(req.session),
                      &resp, sizeof(uint32_t) + sizeof(resp.session_poll));
    if (rc == 0) {
        *state = resp.session_poll.state;
        *choice = resp.session_poll.choice;
    }
    return rc;
}

int ui_ipc_session_cancel(ui_ipc_client_t *c, uint32_t session_id) {
    uix_req_t req = { .type = IPC_REQ_UIX_SESSION_CANCEL };
    req.session.session_id = session_id;
    uix_resp_t resp;
    return transact(c, &req, sizeof(uint32_t) + sizeof(req.session), &resp, sizeof(uint32_t));
}
