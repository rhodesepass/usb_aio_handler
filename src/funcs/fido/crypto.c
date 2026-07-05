#include "crypto.h"

#include "sha256.h"
#include "uECC.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

static int g_urandom_fd = -1;

static int uecc_rng(uint8_t *dest, unsigned size) {
    return crypto_rng(dest, size) ? 1 : 0;
}

bool crypto_init(void) {
    if (g_urandom_fd < 0) {
        g_urandom_fd = open("/dev/urandom", O_RDONLY);
        if (g_urandom_fd < 0) return false;
    }
    uECC_set_rng(uecc_rng);
    return true;
}

bool crypto_rng(uint8_t *buf, size_t len) {
    if (g_urandom_fd < 0) {
        g_urandom_fd = open("/dev/urandom", O_RDONLY);
        if (g_urandom_fd < 0) return false;
    }
    size_t done = 0;
    while (done < len) {
        ssize_t r = read(g_urandom_fd, buf + done, len - done);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            return false;
        }
        done += (size_t)r;
    }
    return true;
}

void crypto_sha256(const void *data, size_t len, uint8_t out[32]) {
    sha256(data, len, out);
}

bool crypto_p256_keypair(uint8_t priv[P256_PRIV_SIZE], uint8_t pub[P256_PUB_SIZE]) {
    return uECC_make_key(pub, priv, uECC_secp256r1()) == 1;
}

bool crypto_p256_pub_from_priv(const uint8_t priv[P256_PRIV_SIZE], uint8_t pub[P256_PUB_SIZE]) {
    return uECC_compute_public_key(priv, pub, uECC_secp256r1()) == 1;
}

bool crypto_p256_sign(const uint8_t priv[P256_PRIV_SIZE], const uint8_t hash[32],
                      uint8_t sig[P256_SIG_SIZE]) {
    return uECC_sign(priv, hash, 32, sig, uECC_secp256r1()) == 1;
}

/* 把一个 32 字节大整数编成 DER INTEGER，写到 out，返回写入字节数 */
static size_t der_int(const uint8_t *val, uint8_t *out) {
    /* 跳过前导 0 */
    int start = 0;
    while (start < 31 && val[start] == 0) start++;
    int len = 32 - start;
    int pad = (val[start] & 0x80) ? 1 : 0;  /* 最高位置 1 需补 0x00 表示正数 */
    size_t i = 0;
    out[i++] = 0x02;
    out[i++] = (uint8_t)(len + pad);
    if (pad) out[i++] = 0x00;
    memcpy(out + i, val + start, len);
    i += len;
    return i;
}

size_t crypto_sig_raw_to_der(const uint8_t sig[P256_SIG_SIZE], uint8_t out[P256_SIG_DER_MAX]) {
    uint8_t body[P256_SIG_DER_MAX];
    size_t n = 0;
    n += der_int(sig, body + n);          /* R */
    n += der_int(sig + 32, body + n);     /* S */
    size_t i = 0;
    out[i++] = 0x30;
    out[i++] = (uint8_t)n;
    memcpy(out + i, body, n);
    i += n;
    return i;
}
