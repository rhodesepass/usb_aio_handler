#ifndef FIDO_CRYPTO_H
#define FIDO_CRYPTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define P256_PRIV_SIZE 32
#define P256_PUB_SIZE 64   /* raw X||Y，不含 0x04 前缀 */
#define P256_SIG_SIZE 64   /* raw R||S */
#define P256_SIG_DER_MAX 72

bool crypto_init(void);

/* 填充随机字节，失败返回 false */
bool crypto_rng(uint8_t *buf, size_t len);

void crypto_sha256(const void *data, size_t len, uint8_t out[32]);

/* 生成 P-256 密钥对：priv[32]，pub[64]=X||Y */
bool crypto_p256_keypair(uint8_t priv[P256_PRIV_SIZE], uint8_t pub[P256_PUB_SIZE]);

bool crypto_p256_pub_from_priv(const uint8_t priv[P256_PRIV_SIZE], uint8_t pub[P256_PUB_SIZE]);

/* 对 32 字节摘要签名，输出 raw R||S（64 字节） */
bool crypto_p256_sign(const uint8_t priv[P256_PRIV_SIZE], const uint8_t hash[32],
                      uint8_t sig[P256_SIG_SIZE]);

/* raw R||S -> DER ECDSA-Sig-Value，返回 DER 长度（<=72），写入 out */
size_t crypto_sig_raw_to_der(const uint8_t sig[P256_SIG_SIZE], uint8_t out[P256_SIG_DER_MAX]);

#endif
