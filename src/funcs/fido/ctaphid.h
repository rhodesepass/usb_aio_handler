#ifndef FIDO_CTAPHID_H
#define FIDO_CTAPHID_H

#include "ffs_hid.h"
#include "fido_ui.h"

#include <stdbool.h>
#include <stdint.h>

#define CTAPHID_MAX_MSG 7609

/* CTAPHID 命令 */
#define CTAPHID_PING 0x01
#define CTAPHID_MSG 0x03
#define CTAPHID_LOCK 0x04
#define CTAPHID_INIT 0x06
#define CTAPHID_WINK 0x08
#define CTAPHID_CBOR 0x10
#define CTAPHID_CANCEL 0x11
#define CTAPHID_KEEPALIVE 0x3B
#define CTAPHID_ERROR 0x3F

/* CTAPHID 错误码 */
#define CTAP1_ERR_INVALID_CMD 0x01
#define CTAP1_ERR_INVALID_PAR 0x02
#define CTAP1_ERR_INVALID_LEN 0x03
#define CTAP1_ERR_INVALID_SEQ 0x04
#define CTAP1_ERR_MSG_TIMEOUT 0x05
#define CTAP1_ERR_CHANNEL_BUSY 0x06
#define CTAP1_ERR_INVALID_CHANNEL 0x0B
#define CTAP1_ERR_OTHER 0x7F

#define CTAPHID_BROADCAST_CID 0xFFFFFFFFu

typedef struct ctaphid {
    ffs_hid_t *hid;
    const fido_ui_t *ui;
    uint32_t next_cid;
    uint32_t cur_cid; /* 当前处理中的 message 的 CID（供 keepalive 用） */

    bool rx_active;
    uint32_t rx_cid;
    uint8_t rx_cmd;
    uint16_t rx_bcnt;
    uint16_t rx_recv;
    uint8_t rx_seq;
    uint8_t rx_buf[CTAPHID_MAX_MSG];
} ctaphid_t;

void ctaphid_init(ctaphid_t *c, ffs_hid_t *hid, const fido_ui_t *ui);

/* 注册给 ffs_hid_set_report_cb 的回调；ctx 传 ctaphid_t* */
void ctaphid_on_report(const uint8_t report[HID_REPORT_SIZE], void *ctx);

#endif
