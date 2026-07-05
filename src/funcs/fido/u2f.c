#include "u2f.h"

#include "crypto.h"
#include "sha256.h"
#include "storage.h"
#include "u2f_attestation.h"

#include <string.h>

#define U2F_INS_REGISTER 0x01
#define U2F_INS_AUTHENTICATE 0x02
#define U2F_INS_VERSION 0x03

#define U2F_AUTH_CHECK_ONLY 0x07
#define U2F_AUTH_ENFORCE 0x03
#define U2F_AUTH_DONT_ENFORCE 0x08

#define SW_NO_ERROR 0x9000
#define SW_CONDITIONS_NOT_SATISFIED 0x6985
#define SW_WRONG_DATA 0x6A80
#define SW_WRONG_LENGTH 0x6700
#define SW_INS_NOT_SUPPORTED 0x6D00
#define SW_CLA_NOT_SUPPORTED 0x6E00

static size_t put_sw(uint8_t *resp, size_t n, uint16_t sw) {
    resp[n] = (uint8_t)(sw >> 8);
    resp[n + 1] = (uint8_t)(sw & 0xff);
    return n + 2;
}

static size_t sw_only(uint8_t *resp, uint16_t sw) { return put_sw(resp, 0, sw); }

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/* 解析 APDU，提取数据字段。支持 U2F 常用的 extended length 与 short 形式。 */
static bool parse_apdu(const uint8_t *req, size_t len, uint8_t *ins, uint8_t *p1,
                       const uint8_t **data, size_t *dlen) {
    if (len < 4) return false;
    *ins = req[1];
    *p1 = req[2];
    if (len == 4) {
        *data = NULL;
        *dlen = 0;
        return true;
    }
    if (req[4] == 0 && len >= 7) {
        size_t lc = ((size_t)req[5] << 8) | req[6];
        if (7 + lc > len) return false;
        *data = req + 7;
        *dlen = lc;
    } else {
        size_t lc = req[4];
        if (5 + lc > len) return false;
        *data = req + 5;
        *dlen = lc;
    }
    return true;
}

static size_t do_register(const uint8_t *data, size_t dlen, uint8_t *resp, size_t cap,
                          const fido_ui_t *ui, fido_keepalive_fn ka, void *ka_ctx) {
    if (dlen < 64) return sw_only(resp, SW_WRONG_LENGTH);
    const uint8_t *challenge = data;
    const uint8_t *application = data + 32;

    int up = ui->request_presence(ui->ctx, "U2F 注册", NULL, ka, ka_ctx);
    if (up != FIDO_UP_CONFIRMED) return sw_only(resp, SW_CONDITIONS_NOT_SATISFIED);

    fido_cred_t c;
    memset(&c, 0, sizeof(c));
    uint8_t pub[64];
    if (!crypto_p256_keypair(c.priv, pub)) return sw_only(resp, SW_WRONG_DATA);
    if (!crypto_rng(c.cred_id, CRED_ID_LEN)) return sw_only(resp, SW_WRONG_DATA);
    memcpy(c.rp_id_hash, application, 32); /* U2F application parameter 即 rpIdHash */
    c.sign_count = 0;
    if (!storage_save_cred(&c)) return sw_only(resp, SW_WRONG_DATA);

    uint8_t pub65[65];
    pub65[0] = 0x04;
    memcpy(pub65 + 1, pub, 64);

    /* 签名消息: 0x00 || application(32) || challenge(32) || keyHandle || pubkey(65) */
    uint8_t digest[32];
    {
        sha256_ctx s;
        sha256_init(&s);
        uint8_t rfu = 0x00;
        sha256_update(&s, &rfu, 1);
        sha256_update(&s, application, 32);
        sha256_update(&s, challenge, 32);
        sha256_update(&s, c.cred_id, CRED_ID_LEN);
        sha256_update(&s, pub65, 65);
        sha256_final(&s, digest);
    }
    uint8_t sig_raw[64];
    if (!crypto_p256_sign(u2f_attest_key, digest, sig_raw)) return sw_only(resp, SW_WRONG_DATA);
    uint8_t sig_der[72];
    size_t sig_len = crypto_sig_raw_to_der(sig_raw, sig_der);

    size_t n = 0;
    if (1 + 65 + 1 + CRED_ID_LEN + u2f_attest_cert_len + sig_len + 2 > cap)
        return sw_only(resp, SW_WRONG_DATA);
    resp[n++] = 0x05; /* reserved */
    memcpy(resp + n, pub65, 65);
    n += 65;
    resp[n++] = (uint8_t)CRED_ID_LEN;
    memcpy(resp + n, c.cred_id, CRED_ID_LEN);
    n += CRED_ID_LEN;
    memcpy(resp + n, u2f_attest_cert, u2f_attest_cert_len);
    n += u2f_attest_cert_len;
    memcpy(resp + n, sig_der, sig_len);
    n += sig_len;
    return put_sw(resp, n, SW_NO_ERROR);
}

static size_t do_authenticate(uint8_t p1, const uint8_t *data, size_t dlen, uint8_t *resp,
                              size_t cap, const fido_ui_t *ui, fido_keepalive_fn ka,
                              void *ka_ctx) {
    (void)cap;
    if (dlen < 65) return sw_only(resp, SW_WRONG_LENGTH);
    const uint8_t *challenge = data;
    const uint8_t *application = data + 32;
    uint8_t kh_len = data[64];
    if (dlen < (size_t)65 + kh_len) return sw_only(resp, SW_WRONG_LENGTH);
    const uint8_t *kh = data + 65;
    if (kh_len != CRED_ID_LEN) return sw_only(resp, SW_WRONG_DATA);

    fido_cred_t c;
    if (!storage_load_cred(kh, &c)) return sw_only(resp, SW_WRONG_DATA);
    if (memcmp(c.rp_id_hash, application, 32) != 0) return sw_only(resp, SW_WRONG_DATA);

    /* check-only：句柄有效则返回 6985，不签名 */
    if (p1 == U2F_AUTH_CHECK_ONLY) return sw_only(resp, SW_CONDITIONS_NOT_SATISFIED);

    int up = ui->request_presence(ui->ctx, "U2F 登录", NULL, ka, ka_ctx);
    if (up != FIDO_UP_CONFIRMED) return sw_only(resp, SW_CONDITIONS_NOT_SATISFIED);

    c.sign_count++;
    storage_update_count(c.cred_id, c.sign_count);

    uint8_t user_presence = 0x01;
    uint8_t counter[4];
    put_be32(counter, c.sign_count);

    /* 签名消息: application(32) || userPresence(1) || counter(4) || challenge(32) */
    uint8_t digest[32];
    {
        sha256_ctx s;
        sha256_init(&s);
        sha256_update(&s, application, 32);
        sha256_update(&s, &user_presence, 1);
        sha256_update(&s, counter, 4);
        sha256_update(&s, challenge, 32);
        sha256_final(&s, digest);
    }
    uint8_t sig_raw[64];
    if (!crypto_p256_sign(c.priv, digest, sig_raw)) return sw_only(resp, SW_WRONG_DATA);
    uint8_t sig_der[72];
    size_t sig_len = crypto_sig_raw_to_der(sig_raw, sig_der);

    size_t n = 0;
    resp[n++] = user_presence;
    memcpy(resp + n, counter, 4);
    n += 4;
    memcpy(resp + n, sig_der, sig_len);
    n += sig_len;
    return put_sw(resp, n, SW_NO_ERROR);
}

size_t u2f_handle(const uint8_t *req, size_t len, uint8_t *resp, size_t cap, const fido_ui_t *ui,
                  fido_keepalive_fn ka, void *ka_ctx) {
    uint8_t ins, p1;
    const uint8_t *data;
    size_t dlen;
    if (!parse_apdu(req, len, &ins, &p1, &data, &dlen)) return sw_only(resp, SW_WRONG_LENGTH);

    switch (ins) {
        case U2F_INS_REGISTER:
            return do_register(data, dlen, resp, cap, ui, ka, ka_ctx);
        case U2F_INS_AUTHENTICATE:
            return do_authenticate(p1, data, dlen, resp, cap, ui, ka, ka_ctx);
        case U2F_INS_VERSION: {
            const char *v = "U2F_V2";
            size_t vl = strlen(v);
            memcpy(resp, v, vl);
            return put_sw(resp, vl, SW_NO_ERROR);
        }
        default:
            return sw_only(resp, SW_INS_NOT_SUPPORTED);
    }
}
