#ifndef FIDO_U2F_ATTESTATION_H
#define FIDO_U2F_ATTESTATION_H

#include <stddef.h>
#include <stdint.h>

/* demo 用固定 U2F attestation 证书（DER）与对应 P-256 私钥（raw 32 字节）。
 * 由 tools/gen_attestation.sh 用 openssl 离线生成。安全性不考虑。 */
extern const uint8_t u2f_attest_cert[];
extern const size_t u2f_attest_cert_len;
extern const uint8_t u2f_attest_key[32];

#endif
