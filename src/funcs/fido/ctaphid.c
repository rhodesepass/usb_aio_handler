#include "ctaphid.h"

#include "ctap2.h"
#include "u2f.h"

#include <string.h>

/* CTAPHID capabilities */
#define CAPABILITY_WINK 0x01
#define CAPABILITY_CBOR 0x04
#define CAPABILITY_NMSG 0x08

static uint32_t rd_cid(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static void wr_cid(uint8_t *p, uint32_t cid) {
    p[0] = (uint8_t)(cid >> 24);
    p[1] = (uint8_t)(cid >> 16);
    p[2] = (uint8_t)(cid >> 8);
    p[3] = (uint8_t)cid;
}

static void send_message(ctaphid_t *c, uint32_t cid, uint8_t cmd, const uint8_t *data,
                         size_t len) {
    uint8_t pkt[HID_REPORT_SIZE];
    size_t off = 0;

    memset(pkt, 0, sizeof(pkt));
    wr_cid(pkt, cid);
    pkt[4] = cmd | 0x80;
    pkt[5] = (uint8_t)(len >> 8);
    pkt[6] = (uint8_t)(len & 0xff);
    size_t chunk = len < 57 ? len : 57;
    if (chunk) memcpy(pkt + 7, data, chunk);
    off = chunk;
    ffs_hid_send_report(c->hid, pkt, HID_REPORT_SIZE);

    uint8_t seq = 0;
    while (off < len) {
        memset(pkt, 0, sizeof(pkt));
        wr_cid(pkt, cid);
        pkt[4] = seq++;
        chunk = (len - off) < 59 ? (len - off) : 59;
        memcpy(pkt + 5, data + off, chunk);
        off += chunk;
        ffs_hid_send_report(c->hid, pkt, HID_REPORT_SIZE);
    }
}

static void send_error(ctaphid_t *c, uint32_t cid, uint8_t code) {
    send_message(c, cid, CTAPHID_ERROR, &code, 1);
}

/* 供协议层在等待 UP 时发 KEEPALIVE */
static void keepalive_cb(void *ctx, uint8_t status) {
    ctaphid_t *c = (ctaphid_t *)ctx;
    send_message(c, c->cur_cid, CTAPHID_KEEPALIVE, &status, 1);
}

static void handle_init(ctaphid_t *c, uint32_t cid, const uint8_t *nonce, uint16_t len) {
    if (len < 8) {
        send_error(c, cid, CTAP1_ERR_INVALID_LEN);
        return;
    }
    uint32_t newcid = (cid == CTAPHID_BROADCAST_CID) ? c->next_cid++ : cid;
    if (c->next_cid == CTAPHID_BROADCAST_CID) c->next_cid = 1; /* 回绕避开广播值 */

    uint8_t resp[17];
    memcpy(resp, nonce, 8);
    wr_cid(resp + 8, newcid);
    resp[12] = 2; /* CTAPHID protocol version */
    resp[13] = 1; /* major */
    resp[14] = 0; /* minor */
    resp[15] = 0; /* build */
    resp[16] = CAPABILITY_CBOR | CAPABILITY_WINK; /* 支持 CBOR 与 MSG(不置 NMSG) */
    send_message(c, cid, CTAPHID_INIT, resp, sizeof(resp));
}

static void dispatch(ctaphid_t *c, uint32_t cid, uint8_t cmd, const uint8_t *data, uint16_t len) {
    c->cur_cid = cid;
    switch (cmd) {
        case CTAPHID_INIT:
            handle_init(c, cid, data, len);
            break;
        case CTAPHID_PING:
            send_message(c, cid, CTAPHID_PING, data, len);
            break;
        case CTAPHID_WINK:
            send_message(c, cid, CTAPHID_WINK, NULL, 0);
            break;
        case CTAPHID_CBOR: {
            static uint8_t resp[2048];
            size_t rn = ctap2_handle(data, len, resp, sizeof(resp), c->ui, keepalive_cb, c);
            send_message(c, cid, CTAPHID_CBOR, resp, rn);
            break;
        }
        case CTAPHID_MSG: {
            static uint8_t resp[2048];
            size_t rn = u2f_handle(data, len, resp, sizeof(resp), c->ui, keepalive_cb, c);
            send_message(c, cid, CTAPHID_MSG, resp, rn);
            break;
        }
        case CTAPHID_CANCEL:
            /* 同步模型下 UP 等待时收不到包，这里无挂起操作可取消 */
            break;
        default:
            send_error(c, cid, CTAP1_ERR_INVALID_CMD);
            break;
    }
}

void ctaphid_init(ctaphid_t *c, ffs_hid_t *hid, const fido_ui_t *ui) {
    memset(c, 0, sizeof(*c));
    c->hid = hid;
    c->ui = ui;
    c->next_cid = 1;
}

void ctaphid_on_report(const uint8_t report[HID_REPORT_SIZE], void *ctx) {
    ctaphid_t *c = (ctaphid_t *)ctx;
    uint32_t cid = rd_cid(report);
    bool is_init = (report[4] & 0x80) != 0;

    if (is_init) {
        uint8_t cmd = report[4] & 0x7f;
        uint16_t bcnt = (uint16_t)((report[5] << 8) | report[6]);

        if (bcnt > CTAPHID_MAX_MSG) {
            send_error(c, cid, CTAP1_ERR_INVALID_LEN);
            return;
        }
        /* INIT 不参与大消息组装，单包足够 */
        if (cmd == CTAPHID_INIT) {
            uint16_t n = bcnt < 57 ? bcnt : 57;
            dispatch(c, cid, cmd, report + 7, n);
            c->rx_active = false;
            return;
        }
        if (cid == CTAPHID_BROADCAST_CID) {
            send_error(c, cid, CTAP1_ERR_INVALID_CHANNEL);
            return;
        }
        /* 开始组装 */
        c->rx_active = true;
        c->rx_cid = cid;
        c->rx_cmd = cmd;
        c->rx_bcnt = bcnt;
        c->rx_seq = 0;
        uint16_t chunk = bcnt < 57 ? bcnt : 57;
        memcpy(c->rx_buf, report + 7, chunk);
        c->rx_recv = chunk;
        if (c->rx_recv >= c->rx_bcnt) {
            c->rx_active = false;
            dispatch(c, c->rx_cid, c->rx_cmd, c->rx_buf, c->rx_bcnt);
        }
    } else {
        /* continuation */
        uint8_t seq = report[4];
        if (!c->rx_active || cid != c->rx_cid) {
            return; /* 无对应进行中的传输，忽略 */
        }
        if (seq != c->rx_seq) {
            send_error(c, cid, CTAP1_ERR_INVALID_SEQ);
            c->rx_active = false;
            return;
        }
        c->rx_seq++;
        uint16_t remain = c->rx_bcnt - c->rx_recv;
        uint16_t chunk = remain < 59 ? remain : 59;
        memcpy(c->rx_buf + c->rx_recv, report + 5, chunk);
        c->rx_recv += chunk;
        if (c->rx_recv >= c->rx_bcnt) {
            c->rx_active = false;
            dispatch(c, c->rx_cid, c->rx_cmd, c->rx_buf, c->rx_bcnt);
        }
    }
}
