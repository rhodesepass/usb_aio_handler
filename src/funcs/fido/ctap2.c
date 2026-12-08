#include "ctap2.h"

#include "cbor.h"
#include "crypto.h"
#include "sha256.h"
#include "storage.h"

#include <stdio.h>
#include <string.h>

/* 固定 AAGUID（demo 用，任意 16 字节） */
static const uint8_t AAGUID[16] = {0xe9, 0xa5, 0x12, 0x00, 0x77, 0x3f, 0x4a, 0x10,
                                   0x88, 0x21, 0x3e, 0x55, 0x01, 0x02, 0x03, 0x04};

#define FLAG_UP 0x01
#define FLAG_UV 0x04
#define FLAG_AT 0x40

/* getNextAssertion 跨调用状态 */
#define MAX_ASSERT 8
static fido_cred_t g_creds[MAX_ASSERT];
static int g_cred_count;
static int g_cred_idx;
static uint8_t g_cdh[32];

static size_t err_resp(uint8_t *resp, uint8_t code) {
    resp[0] = code;
    return 1;
}

/* 把 reader 当前的 text string 拷到 out（带 NUL），失败返回 false */
static bool read_text(cbor_reader *r, char *out, size_t cap) {
    const uint8_t *p;
    size_t n;
    if (!cbor_r_text(r, &p, &n)) return false;
    if (n >= cap) n = cap - 1;
    memcpy(out, p, n);
    out[n] = '\0';
    return true;
}

/* 解析 rp map，取 id */
static bool parse_rp(cbor_reader *r, char *rp_id, size_t cap) {
    size_t n;
    if (!cbor_r_map(r, &n)) return false;
    bool got_id = false;
    for (size_t i = 0; i < n; i++) {
        char key[32];
        if (!read_text(r, key, sizeof(key))) return false;
        if (strcmp(key, "id") == 0) {
            if (!read_text(r, rp_id, cap)) return false;
            got_id = true;
        } else {
            if (!cbor_r_skip(r)) return false;
        }
    }
    return got_id;
}

/* 解析 user map，取 id(bstr) 和 name(tstr) */
static bool parse_user(cbor_reader *r, uint8_t *uid, size_t *uid_len, size_t uid_cap, char *uname,
                       size_t uname_cap) {
    size_t n;
    if (!cbor_r_map(r, &n)) return false;
    *uid_len = 0;
    uname[0] = '\0';
    bool got_id = false;
    for (size_t i = 0; i < n; i++) {
        char key[32];
        if (!read_text(r, key, sizeof(key))) return false;
        if (strcmp(key, "id") == 0) {
            const uint8_t *p;
            size_t l;
            if (!cbor_r_bytes(r, &p, &l)) return false;
            if (l > uid_cap) l = uid_cap;
            memcpy(uid, p, l);
            *uid_len = l;
            got_id = true;
        } else if (strcmp(key, "name") == 0) {
            if (!read_text(r, uname, uname_cap)) return false;
        } else {
            if (!cbor_r_skip(r)) return false;
        }
    }
    return got_id;
}

/* pubKeyCredParams：检查是否含 ES256(-7) */
static bool parse_pubkey_params_has_es256(cbor_reader *r) {
    size_t n;
    if (!cbor_r_array(r, &n)) return false;
    bool found = false;
    for (size_t i = 0; i < n; i++) {
        size_t m;
        if (!cbor_r_map(r, &m)) return false;
        for (size_t j = 0; j < m; j++) {
            char key[16];
            if (!read_text(r, key, sizeof(key))) return false;
            if (strcmp(key, "alg") == 0) {
                int64_t alg;
                if (!cbor_r_int(r, &alg)) return false;
                if (alg == -7) found = true;
            } else {
                if (!cbor_r_skip(r)) return false;
            }
        }
    }
    return found;
}

/* 写 COSE EC2 P-256 公钥到 writer */
static void write_cose_key(cbor_writer *w, const uint8_t pub[64]) {
    cbor_w_map(w, 5);
    cbor_w_int(w, 1);
    cbor_w_int(w, 2); /* kty: EC2 */
    cbor_w_int(w, 3);
    cbor_w_int(w, -7); /* alg: ES256 */
    cbor_w_int(w, -1);
    cbor_w_int(w, 1); /* crv: P-256 */
    cbor_w_int(w, -2);
    cbor_w_bytes(w, pub, 32); /* x */
    cbor_w_int(w, -3);
    cbor_w_bytes(w, pub + 32, 32); /* y */
}

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static size_t handle_get_info(uint8_t *resp, size_t cap) {
    cbor_writer w;
    cbor_w_init(&w, resp + 1, cap - 1);
    cbor_w_map(&w, 4);
    /* 1: versions */
    cbor_w_int(&w, 1);
    cbor_w_array(&w, 2);
    cbor_w_text(&w, "U2F_V2");
    cbor_w_text(&w, "FIDO_2_0");
    /* 3: aaguid */
    cbor_w_int(&w, 3);
    cbor_w_bytes(&w, AAGUID, 16);
    /* 4: options（rk/up/uv，键按 CTAP 规范的 canonical 顺序：长度相同按字节序 rk<up<uv）。
     * 我们把物理按键确认同时当作 user verification，故声明 uv:true，让要求 UV 的
     * RP（如默认 webauthn.io）也能用，无需 PIN。 */
    cbor_w_int(&w, 4);
    cbor_w_map(&w, 3);
    cbor_w_text(&w, "rk");
    cbor_w_bool(&w, true);
    cbor_w_text(&w, "up");
    cbor_w_bool(&w, true);
    cbor_w_text(&w, "uv");
    cbor_w_bool(&w, true);
    /* 5: maxMsgSize */
    cbor_w_int(&w, 5);
    cbor_w_uint(&w, 1200);
    if (w.err) return err_resp(resp, CTAP2_ERR_OTHER);
    resp[0] = CTAP2_OK;
    return 1 + w.len;
}

static size_t handle_make_credential(const uint8_t *req, size_t len, uint8_t *resp, size_t cap,
                                     const fido_ui_t *ui, fido_keepalive_fn ka, void *ka_ctx) {
    cbor_reader r;
    cbor_r_init(&r, req, len);
    size_t mcount;
    if (!cbor_r_map(&r, &mcount)) return err_resp(resp, CTAP2_ERR_INVALID_CBOR);

    uint8_t cdh[32];
    bool got_cdh = false;
    char rp_id[MAX_RP_ID] = {0};
    bool got_rp = false;
    uint8_t uid[MAX_USER_ID];
    size_t uid_len = 0;
    char uname[MAX_USER_NAME] = {0};
    bool got_user = false;
    bool has_es256 = false;

    for (size_t i = 0; i < mcount; i++) {
        uint64_t key;
        if (!cbor_r_uint(&r, &key)) return err_resp(resp, CTAP2_ERR_INVALID_CBOR);
        switch (key) {
            case 1: {
                const uint8_t *p;
                size_t l;
                if (!cbor_r_bytes(&r, &p, &l) || l != 32)
                    return err_resp(resp, CTAP2_ERR_INVALID_CBOR);
                memcpy(cdh, p, 32);
                got_cdh = true;
                break;
            }
            case 2:
                if (!parse_rp(&r, rp_id, sizeof(rp_id)))
                    return err_resp(resp, CTAP2_ERR_INVALID_CBOR);
                got_rp = true;
                break;
            case 3:
                if (!parse_user(&r, uid, &uid_len, sizeof(uid), uname, sizeof(uname)))
                    return err_resp(resp, CTAP2_ERR_INVALID_CBOR);
                got_user = true;
                break;
            case 4:
                has_es256 = parse_pubkey_params_has_es256(&r);
                break;
            default:
                if (!cbor_r_skip(&r)) return err_resp(resp, CTAP2_ERR_INVALID_CBOR);
                break;
        }
    }

    fprintf(stderr, "[mc] cdh=%d rp=%d user=%d es256=%d rp_id=%s user=%s\n", got_cdh, got_rp,
            got_user, has_es256, rp_id, uname);
    if (!got_cdh || !got_rp || !got_user) return err_resp(resp, CTAP2_ERR_MISSING_PARAMETER);
    if (!has_es256) return err_resp(resp, CTAP2_ERR_UNSUPPORTED_ALGORITHM);

    int up = ui->request_presence(ui->ctx, rp_id, uname, ka, ka_ctx);
    if (up == FIDO_UP_TIMEOUT) return err_resp(resp, CTAP2_ERR_USER_ACTION_TIMEOUT);
    if (up != FIDO_UP_CONFIRMED) return err_resp(resp, CTAP2_ERR_OPERATION_DENIED);

    fido_cred_t c;
    memset(&c, 0, sizeof(c));
    uint8_t pub[64];
    if (!crypto_p256_keypair(c.priv, pub)) return err_resp(resp, CTAP2_ERR_OTHER);
    if (!crypto_rng(c.cred_id, CRED_ID_LEN)) return err_resp(resp, CTAP2_ERR_OTHER);
    crypto_sha256(rp_id, strlen(rp_id), c.rp_id_hash);
    c.sign_count = 0;
    snprintf(c.rp_id, sizeof(c.rp_id), "%s", rp_id);
    snprintf(c.user_name, sizeof(c.user_name), "%s", uname);
    memcpy(c.user_id, uid, uid_len);
    c.user_id_len = uid_len;
    if (!storage_save_cred(&c)) return err_resp(resp, CTAP2_ERR_OTHER);

    /* authData = rpIdHash | flags | signCount | attestedCredData */
    uint8_t ad[512];
    size_t ad_len = 0;
    memcpy(ad, c.rp_id_hash, 32);
    ad_len = 32;
    ad[ad_len++] = FLAG_UP | FLAG_UV | FLAG_AT; /* 按键即视为 UP+UV */
    put_be32(ad + ad_len, c.sign_count);
    ad_len += 4;
    memcpy(ad + ad_len, AAGUID, 16);
    ad_len += 16;
    ad[ad_len++] = (uint8_t)(CRED_ID_LEN >> 8);
    ad[ad_len++] = (uint8_t)(CRED_ID_LEN & 0xff);
    memcpy(ad + ad_len, c.cred_id, CRED_ID_LEN);
    ad_len += CRED_ID_LEN;
    {
        cbor_writer cw;
        cbor_w_init(&cw, ad + ad_len, sizeof(ad) - ad_len);
        write_cose_key(&cw, pub);
        if (cw.err) return err_resp(resp, CTAP2_ERR_OTHER);
        ad_len += cw.len;
    }

    /* self-attestation：对 sha256(authData || clientDataHash) 用新私钥签名 */
    uint8_t digest[32];
    {
        sha256_ctx s;
        sha256_init(&s);
        sha256_update(&s, ad, ad_len);
        sha256_update(&s, cdh, 32);
        sha256_final(&s, digest);
    }
    uint8_t sig_raw[64];
    if (!crypto_p256_sign(c.priv, digest, sig_raw)) return err_resp(resp, CTAP2_ERR_OTHER);
    uint8_t sig_der[72];
    size_t sig_der_len = crypto_sig_raw_to_der(sig_raw, sig_der);

    cbor_writer w;
    cbor_w_init(&w, resp + 1, cap - 1);
    cbor_w_map(&w, 3);
    cbor_w_int(&w, 1);
    cbor_w_text(&w, "packed"); /* fmt */
    cbor_w_int(&w, 2);
    cbor_w_bytes(&w, ad, ad_len); /* authData */
    cbor_w_int(&w, 3);
    cbor_w_map(&w, 2); /* attStmt：self-attestation，无 x5c */
    cbor_w_text(&w, "alg");
    cbor_w_int(&w, -7);
    cbor_w_text(&w, "sig");
    cbor_w_bytes(&w, sig_der, sig_der_len);
    if (w.err) return err_resp(resp, CTAP2_ERR_OTHER);
    resp[0] = CTAP2_OK;
    return 1 + w.len;
}

/* 用 g_creds[idx] 组一条断言响应。total>1 时（仅首条）附带 numberOfCredentials。 */
static size_t build_assertion(int idx, int total, uint8_t *resp, size_t cap) {
    fido_cred_t *c = &g_creds[idx];
    c->sign_count++;
    storage_update_count(c->cred_id, c->sign_count);

    uint8_t ad[64];
    size_t ad_len = 0;
    memcpy(ad, c->rp_id_hash, 32);
    ad_len = 32;
    ad[ad_len++] = FLAG_UP | FLAG_UV; /* 按键即视为 UP+UV */
    put_be32(ad + ad_len, c->sign_count);
    ad_len += 4;

    uint8_t digest[32];
    {
        sha256_ctx s;
        sha256_init(&s);
        sha256_update(&s, ad, ad_len);
        sha256_update(&s, g_cdh, 32);
        sha256_final(&s, digest);
    }
    uint8_t sig_raw[64];
    if (!crypto_p256_sign(c->priv, digest, sig_raw)) return err_resp(resp, CTAP2_ERR_OTHER);
    uint8_t sig_der[72];
    size_t sig_der_len = crypto_sig_raw_to_der(sig_raw, sig_der);

    cbor_writer w;
    cbor_w_init(&w, resp + 1, cap - 1);
    size_t nmap = (total > 1) ? 5 : 4;
    cbor_w_map(&w, nmap);
    /* 1: credential {id, type} */
    cbor_w_int(&w, 1);
    cbor_w_map(&w, 2);
    cbor_w_text(&w, "id");
    cbor_w_bytes(&w, c->cred_id, CRED_ID_LEN);
    cbor_w_text(&w, "type");
    cbor_w_text(&w, "public-key");
    /* 2: authData */
    cbor_w_int(&w, 2);
    cbor_w_bytes(&w, ad, ad_len);
    /* 3: signature */
    cbor_w_int(&w, 3);
    cbor_w_bytes(&w, sig_der, sig_der_len);
    /* 4: user {id} */
    cbor_w_int(&w, 4);
    cbor_w_map(&w, 1);
    cbor_w_text(&w, "id");
    cbor_w_bytes(&w, c->user_id, c->user_id_len);
    /* 5: numberOfCredentials（仅首条且多于一个时） */
    if (total > 1) {
        cbor_w_int(&w, 5);
        cbor_w_uint(&w, (uint64_t)total);
    }
    if (w.err) return err_resp(resp, CTAP2_ERR_OTHER);
    resp[0] = CTAP2_OK;
    return 1 + w.len;
}

static size_t handle_get_assertion(const uint8_t *req, size_t len, uint8_t *resp, size_t cap,
                                   const fido_ui_t *ui, fido_keepalive_fn ka, void *ka_ctx) {
    cbor_reader r;
    cbor_r_init(&r, req, len);
    size_t mcount;
    if (!cbor_r_map(&r, &mcount)) return err_resp(resp, CTAP2_ERR_INVALID_CBOR);

    char rp_id[MAX_RP_ID] = {0};
    bool got_rp = false, got_cdh = false;
    uint8_t cdh[32];
    /* allowList：最多记录 MAX_ASSERT 个 credId */
    uint8_t allow[MAX_ASSERT][CRED_ID_LEN];
    int allow_count = 0;
    bool has_allow = false;

    for (size_t i = 0; i < mcount; i++) {
        uint64_t key;
        if (!cbor_r_uint(&r, &key)) return err_resp(resp, CTAP2_ERR_INVALID_CBOR);
        switch (key) {
            case 1:
                if (!read_text(&r, rp_id, sizeof(rp_id)))
                    return err_resp(resp, CTAP2_ERR_INVALID_CBOR);
                got_rp = true;
                break;
            case 2: {
                const uint8_t *p;
                size_t l;
                if (!cbor_r_bytes(&r, &p, &l) || l != 32)
                    return err_resp(resp, CTAP2_ERR_INVALID_CBOR);
                memcpy(cdh, p, 32);
                got_cdh = true;
                break;
            }
            case 3: {
                size_t arr;
                if (!cbor_r_array(&r, &arr)) return err_resp(resp, CTAP2_ERR_INVALID_CBOR);
                has_allow = true;
                for (size_t j = 0; j < arr; j++) {
                    size_t m;
                    if (!cbor_r_map(&r, &m)) return err_resp(resp, CTAP2_ERR_INVALID_CBOR);
                    for (size_t k = 0; k < m; k++) {
                        char ekey[16];
                        if (!read_text(&r, ekey, sizeof(ekey)))
                            return err_resp(resp, CTAP2_ERR_INVALID_CBOR);
                        if (strcmp(ekey, "id") == 0) {
                            const uint8_t *p;
                            size_t l;
                            if (!cbor_r_bytes(&r, &p, &l))
                                return err_resp(resp, CTAP2_ERR_INVALID_CBOR);
                            if (l == CRED_ID_LEN && allow_count < MAX_ASSERT) {
                                memcpy(allow[allow_count++], p, CRED_ID_LEN);
                            }
                        } else {
                            if (!cbor_r_skip(&r)) return err_resp(resp, CTAP2_ERR_INVALID_CBOR);
                        }
                    }
                }
                break;
            }
            default:
                if (!cbor_r_skip(&r)) return err_resp(resp, CTAP2_ERR_INVALID_CBOR);
                break;
        }
    }

    if (!got_rp || !got_cdh) return err_resp(resp, CTAP2_ERR_MISSING_PARAMETER);

    uint8_t rp_hash[32];
    crypto_sha256(rp_id, strlen(rp_id), rp_hash);

    /* 收集候选凭据 */
    g_cred_count = 0;
    g_cred_idx = 0;
    memcpy(g_cdh, cdh, 32);
    if (has_allow) {
        for (int i = 0; i < allow_count && g_cred_count < MAX_ASSERT; i++) {
            fido_cred_t c;
            if (storage_load_cred(allow[i], &c) && memcmp(c.rp_id_hash, rp_hash, 32) == 0) {
                g_creds[g_cred_count++] = c;
            }
        }
    } else {
        int n = storage_find_by_rp(rp_hash, g_creds, MAX_ASSERT);
        if (n > 0) g_cred_count = n;
    }

    if (g_cred_count == 0) return err_resp(resp, CTAP2_ERR_NO_CREDENTIALS);

    int up = ui->request_presence(ui->ctx, rp_id, g_creds[0].user_name, ka, ka_ctx);
    if (up == FIDO_UP_TIMEOUT) return err_resp(resp, CTAP2_ERR_USER_ACTION_TIMEOUT);
    if (up != FIDO_UP_CONFIRMED) return err_resp(resp, CTAP2_ERR_OPERATION_DENIED);

    size_t out = build_assertion(0, g_cred_count, resp, cap);
    g_cred_idx = 1;
    return out;
}

static size_t handle_get_next_assertion(uint8_t *resp, size_t cap) {
    if (g_cred_idx <= 0 || g_cred_idx >= g_cred_count)
        return err_resp(resp, CTAP2_ERR_NO_CREDENTIALS);
    size_t out = build_assertion(g_cred_idx, 0, resp, cap);
    g_cred_idx++;
    return out;
}

static size_t handle_reset(uint8_t *resp, const fido_ui_t *ui, fido_keepalive_fn ka,
                           void *ka_ctx) {
    int up = ui->request_presence(ui->ctx, "重置 / Reset", "清空全部凭据?", ka, ka_ctx);
    if (up != FIDO_UP_CONFIRMED) return err_resp(resp, CTAP2_ERR_OPERATION_DENIED);
    if (!storage_reset()) return err_resp(resp, CTAP2_ERR_OTHER);
    return err_resp(resp, CTAP2_OK);
}

size_t ctap2_handle(const uint8_t *req, size_t len, uint8_t *resp, size_t cap,
                    const fido_ui_t *ui, fido_keepalive_fn ka, void *ka_ctx) {
    if (len < 1) return err_resp(resp, CTAP2_ERR_INVALID_CBOR);
    uint8_t cmd = req[0];
    const uint8_t *body = req + 1;
    size_t body_len = len - 1;
    fprintf(stderr, "[ctap2] cmd=0x%02x len=%zu\n", cmd, len);

    switch (cmd) {
        case CTAP2_CMD_GET_INFO:
            return handle_get_info(resp, cap);
        case CTAP2_CMD_MAKE_CREDENTIAL:
            return handle_make_credential(body, body_len, resp, cap, ui, ka, ka_ctx);
        case CTAP2_CMD_GET_ASSERTION:
            return handle_get_assertion(body, body_len, resp, cap, ui, ka, ka_ctx);
        case CTAP2_CMD_GET_NEXT_ASSERTION:
            return handle_get_next_assertion(resp, cap);
        case CTAP2_CMD_RESET:
            return handle_reset(resp, ui, ka, ka_ctx);
        default:
            return err_resp(resp, CTAP1_ERR_INVALID_COMMAND);
    }
}
