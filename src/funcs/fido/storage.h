#ifndef FIDO_STORAGE_H
#define FIDO_STORAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CRED_ID_LEN 32
#define MAX_RP_ID 128
#define MAX_USER_NAME 128
#define MAX_USER_ID 64

/* 一条 resident 凭据。安全性不考虑：私钥明文落盘。 */
typedef struct {
    uint8_t cred_id[CRED_ID_LEN];
    uint8_t priv[32];
    uint8_t rp_id_hash[32];
    uint32_t sign_count;
    char rp_id[MAX_RP_ID];        /* CTAP2 才有，U2F 留空，仅 UI 显示用 */
    char user_name[MAX_USER_NAME]; /* UI 显示用 */
    uint8_t user_id[MAX_USER_ID];
    size_t user_id_len;
} fido_cred_t;

/* 凭据目录路径（默认 /root/.epass/.fido），可在 init 前用环境变量 FIDO_CRED_DIR 覆盖 */
bool storage_init(void);

bool storage_save_cred(const fido_cred_t *c);
bool storage_load_cred(const uint8_t cred_id[CRED_ID_LEN], fido_cred_t *out);
bool storage_update_count(const uint8_t cred_id[CRED_ID_LEN], uint32_t new_count);

/* 枚举 rpIdHash 匹配的凭据，最多填 max 条，返回条数（<0 出错） */
int storage_find_by_rp(const uint8_t rp_id_hash[32], fido_cred_t *out, int max);

/* 列出全部凭据（设备端密钥管理用），最多 max 条，返回条数（<0 出错） */
int storage_list_all(fido_cred_t *out, int max);

/* 删除单个凭据 */
bool storage_delete(const uint8_t cred_id[CRED_ID_LEN]);

/* 清空所有凭据 */
bool storage_reset(void);

#endif
