#include "cbor.h"

#include <string.h>

/* ===== 编码 ===== */

void cbor_w_init(cbor_writer *w, uint8_t *buf, size_t cap) {
    w->buf = buf;
    w->cap = cap;
    w->len = 0;
    w->err = false;
}

static void w_raw(cbor_writer *w, uint8_t b) {
    if (w->len >= w->cap) {
        w->err = true;
        return;
    }
    w->buf[w->len++] = b;
}

/* major type (3 高位) + 长度参数 */
static void w_head(cbor_writer *w, int major, uint64_t v) {
    uint8_t m = (uint8_t)(major << 5);
    if (v < 24) {
        w_raw(w, m | (uint8_t)v);
    } else if (v < 0x100) {
        w_raw(w, m | 24);
        w_raw(w, (uint8_t)v);
    } else if (v < 0x10000) {
        w_raw(w, m | 25);
        w_raw(w, (uint8_t)(v >> 8));
        w_raw(w, (uint8_t)v);
    } else if (v < 0x100000000ULL) {
        w_raw(w, m | 26);
        w_raw(w, (uint8_t)(v >> 24));
        w_raw(w, (uint8_t)(v >> 16));
        w_raw(w, (uint8_t)(v >> 8));
        w_raw(w, (uint8_t)v);
    } else {
        w_raw(w, m | 27);
        for (int i = 7; i >= 0; i--) w_raw(w, (uint8_t)(v >> (i * 8)));
    }
}

void cbor_w_uint(cbor_writer *w, uint64_t v) { w_head(w, 0, v); }

void cbor_w_int(cbor_writer *w, int64_t v) {
    if (v < 0) {
        w_head(w, 1, (uint64_t)(-1 - v));
    } else {
        w_head(w, 0, (uint64_t)v);
    }
}

void cbor_w_bytes(cbor_writer *w, const uint8_t *data, size_t n) {
    w_head(w, 2, n);
    for (size_t i = 0; i < n; i++) w_raw(w, data[i]);
}

void cbor_w_text(cbor_writer *w, const char *s) {
    size_t n = strlen(s);
    w_head(w, 3, n);
    for (size_t i = 0; i < n; i++) w_raw(w, (uint8_t)s[i]);
}

void cbor_w_array(cbor_writer *w, size_t count) { w_head(w, 4, count); }
void cbor_w_map(cbor_writer *w, size_t count) { w_head(w, 5, count); }

void cbor_w_bool(cbor_writer *w, bool b) { w_raw(w, b ? 0xf5 : 0xf4); }

/* ===== 解码 ===== */

void cbor_r_init(cbor_reader *r, const uint8_t *buf, size_t len) {
    r->buf = buf;
    r->len = len;
    r->pos = 0;
}

int cbor_r_peek_type(cbor_reader *r) {
    if (r->pos >= r->len) return -1;
    return r->buf[r->pos] >> 5;
}

/* 读 head：返回 major、附加值 v；推进 pos */
static bool r_head(cbor_reader *r, int *major, uint64_t *v) {
    if (r->pos >= r->len) return false;
    uint8_t b = r->buf[r->pos++];
    *major = b >> 5;
    uint8_t ai = b & 0x1f;
    if (ai < 24) {
        *v = ai;
        return true;
    }
    int nbytes;
    switch (ai) {
        case 24: nbytes = 1; break;
        case 25: nbytes = 2; break;
        case 26: nbytes = 4; break;
        case 27: nbytes = 8; break;
        default: return false; /* 不支持不定长/保留 */
    }
    if (r->pos + (size_t)nbytes > r->len) return false;
    uint64_t val = 0;
    for (int i = 0; i < nbytes; i++) val = (val << 8) | r->buf[r->pos++];
    *v = val;
    return true;
}

bool cbor_r_uint(cbor_reader *r, uint64_t *out) {
    cbor_reader save = *r;
    int major;
    uint64_t v;
    if (!r_head(r, &major, &v) || major != CBOR_TYPE_UINT) {
        *r = save;
        return false;
    }
    *out = v;
    return true;
}

bool cbor_r_int(cbor_reader *r, int64_t *out) {
    cbor_reader save = *r;
    int major;
    uint64_t v;
    if (!r_head(r, &major, &v)) {
        *r = save;
        return false;
    }
    if (major == CBOR_TYPE_UINT) {
        *out = (int64_t)v;
        return true;
    }
    if (major == CBOR_TYPE_NEGINT) {
        *out = -1 - (int64_t)v;
        return true;
    }
    *r = save;
    return false;
}

static bool r_string(cbor_reader *r, int want_major, const uint8_t **data, size_t *n) {
    cbor_reader save = *r;
    int major;
    uint64_t v;
    if (!r_head(r, &major, &v) || major != want_major) {
        *r = save;
        return false;
    }
    if (r->pos + v > r->len) {
        *r = save;
        return false;
    }
    *data = r->buf + r->pos;
    *n = (size_t)v;
    r->pos += (size_t)v;
    return true;
}

bool cbor_r_bytes(cbor_reader *r, const uint8_t **data, size_t *n) {
    return r_string(r, CBOR_TYPE_BYTES, data, n);
}

bool cbor_r_text(cbor_reader *r, const uint8_t **data, size_t *n) {
    return r_string(r, CBOR_TYPE_TEXT, data, n);
}

bool cbor_r_array(cbor_reader *r, size_t *count) {
    cbor_reader save = *r;
    int major;
    uint64_t v;
    if (!r_head(r, &major, &v) || major != CBOR_TYPE_ARRAY) {
        *r = save;
        return false;
    }
    *count = (size_t)v;
    return true;
}

bool cbor_r_map(cbor_reader *r, size_t *count) {
    cbor_reader save = *r;
    int major;
    uint64_t v;
    if (!r_head(r, &major, &v) || major != CBOR_TYPE_MAP) {
        *r = save;
        return false;
    }
    *count = (size_t)v;
    return true;
}

bool cbor_r_bool(cbor_reader *r, bool *out) {
    if (r->pos >= r->len) return false;
    uint8_t b = r->buf[r->pos];
    if (b == 0xf5) {
        *out = true;
        r->pos++;
        return true;
    }
    if (b == 0xf4) {
        *out = false;
        r->pos++;
        return true;
    }
    return false;
}

bool cbor_r_skip(cbor_reader *r) {
    int major;
    uint64_t v;
    cbor_reader save = *r;
    if (!r_head(r, &major, &v)) {
        *r = save;
        return false;
    }
    switch (major) {
        case CBOR_TYPE_UINT:
        case CBOR_TYPE_NEGINT:
            return true;
        case CBOR_TYPE_BYTES:
        case CBOR_TYPE_TEXT:
            if (r->pos + v > r->len) return false;
            r->pos += (size_t)v;
            return true;
        case CBOR_TYPE_ARRAY:
            for (uint64_t i = 0; i < v; i++) {
                if (!cbor_r_skip(r)) return false;
            }
            return true;
        case CBOR_TYPE_MAP:
            for (uint64_t i = 0; i < v; i++) {
                if (!cbor_r_skip(r)) return false; /* key */
                if (!cbor_r_skip(r)) return false; /* value */
            }
            return true;
        case CBOR_TYPE_TAG:
            return cbor_r_skip(r); /* tag 后跟一个 item */
        case CBOR_TYPE_SIMPLE:
            /* 简单值/float：ai 已含长度信息，r_head 已推进 */
            return true;
        default:
            return false;
    }
}
