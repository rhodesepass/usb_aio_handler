#include "storage.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define STORE_MAGIC 0x31444946u /* "FID1" LE */
#define STORE_VERSION 1

static char g_dir[256] = "/root/.epass/.fido";

static void hex_encode(const uint8_t *in, size_t n, char *out) {
    static const char *h = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[i * 2] = h[in[i] >> 4];
        out[i * 2 + 1] = h[in[i] & 0xf];
    }
    out[n * 2] = '\0';
}

static int hex_decode(const char *in, uint8_t *out, size_t outcap) {
    size_t n = strlen(in);
    if (n != outcap * 2) return -1;
    for (size_t i = 0; i < outcap; i++) {
        int hi, lo;
        char c = in[i * 2];
        char d = in[i * 2 + 1];
        if (c >= '0' && c <= '9') hi = c - '0';
        else if (c >= 'a' && c <= 'f') hi = c - 'a' + 10;
        else return -1;
        if (d >= '0' && d <= '9') lo = d - '0';
        else if (d >= 'a' && d <= 'f') lo = d - 'a' + 10;
        else return -1;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 0;
}

static void cred_path(const uint8_t cred_id[CRED_ID_LEN], char *out, size_t cap) {
    char hex[CRED_ID_LEN * 2 + 1];
    hex_encode(cred_id, CRED_ID_LEN, hex);
    snprintf(out, cap, "%s/%s", g_dir, hex);
}

bool storage_init(void) {
    const char *env = getenv("FIDO_CRED_DIR");
    if (env && *env) {
        snprintf(g_dir, sizeof(g_dir), "%s", env);
    }
    if (mkdir(g_dir, 0700) != 0) {
        struct stat st;
        if (stat(g_dir, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
    }
    return true;
}

/* 文件布局（小端）：
 * u32 magic | u8 version | u8 flags | u32 sign_count
 * priv[32] | rp_id_hash[32]
 * u8 rp_id_len | rp_id[...] | u8 user_name_len | user_name[...] | u8 user_id_len | user_id[...]
 */
bool storage_save_cred(const fido_cred_t *c) {
    char path[320];
    cred_path(c->cred_id, path, sizeof(path));
    FILE *f = fopen(path, "wb");
    if (!f) return false;

    uint8_t hdr[10];
    hdr[0] = STORE_MAGIC & 0xff;
    hdr[1] = (STORE_MAGIC >> 8) & 0xff;
    hdr[2] = (STORE_MAGIC >> 16) & 0xff;
    hdr[3] = (STORE_MAGIC >> 24) & 0xff;
    hdr[4] = STORE_VERSION;
    hdr[5] = 0;
    hdr[6] = c->sign_count & 0xff;
    hdr[7] = (c->sign_count >> 8) & 0xff;
    hdr[8] = (c->sign_count >> 16) & 0xff;
    hdr[9] = (c->sign_count >> 24) & 0xff;

    bool ok = fwrite(hdr, 1, sizeof(hdr), f) == sizeof(hdr) &&
              fwrite(c->priv, 1, 32, f) == 32 &&
              fwrite(c->rp_id_hash, 1, 32, f) == 32;

    uint8_t rp_len = (uint8_t)strnlen(c->rp_id, MAX_RP_ID - 1);
    uint8_t un_len = (uint8_t)strnlen(c->user_name, MAX_USER_NAME - 1);
    uint8_t ui_len = (uint8_t)(c->user_id_len > MAX_USER_ID ? MAX_USER_ID : c->user_id_len);
    ok = ok && fwrite(&rp_len, 1, 1, f) == 1 && fwrite(c->rp_id, 1, rp_len, f) == rp_len;
    ok = ok && fwrite(&un_len, 1, 1, f) == 1 && fwrite(c->user_name, 1, un_len, f) == un_len;
    ok = ok && fwrite(&ui_len, 1, 1, f) == 1 && fwrite(c->user_id, 1, ui_len, f) == ui_len;

    fclose(f);
    return ok;
}

static bool load_from_file(const char *path, const uint8_t cred_id[CRED_ID_LEN], fido_cred_t *out) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    memset(out, 0, sizeof(*out));
    uint8_t hdr[10];
    bool ok = fread(hdr, 1, sizeof(hdr), f) == sizeof(hdr);
    if (ok) {
        uint32_t magic = hdr[0] | (hdr[1] << 8) | (hdr[2] << 16) | ((uint32_t)hdr[3] << 24);
        ok = (magic == STORE_MAGIC && hdr[4] == STORE_VERSION);
    }
    if (ok) {
        out->sign_count = hdr[6] | (hdr[7] << 8) | (hdr[8] << 16) | ((uint32_t)hdr[9] << 24);
        ok = fread(out->priv, 1, 32, f) == 32 && fread(out->rp_id_hash, 1, 32, f) == 32;
    }
    if (ok) {
        uint8_t len;
        if (fread(&len, 1, 1, f) == 1 && len < MAX_RP_ID) {
            ok = fread(out->rp_id, 1, len, f) == len;
            out->rp_id[len] = '\0';
        } else ok = false;
    }
    if (ok) {
        uint8_t len;
        if (fread(&len, 1, 1, f) == 1 && len < MAX_USER_NAME) {
            ok = fread(out->user_name, 1, len, f) == len;
            out->user_name[len] = '\0';
        } else ok = false;
    }
    if (ok) {
        uint8_t len;
        if (fread(&len, 1, 1, f) == 1 && len <= MAX_USER_ID) {
            ok = fread(out->user_id, 1, len, f) == len;
            out->user_id_len = len;
        } else ok = false;
    }
    fclose(f);
    if (ok && cred_id) memcpy(out->cred_id, cred_id, CRED_ID_LEN);
    return ok;
}

bool storage_load_cred(const uint8_t cred_id[CRED_ID_LEN], fido_cred_t *out) {
    char path[320];
    cred_path(cred_id, path, sizeof(path));
    return load_from_file(path, cred_id, out);
}

bool storage_update_count(const uint8_t cred_id[CRED_ID_LEN], uint32_t new_count) {
    fido_cred_t c;
    if (!storage_load_cred(cred_id, &c)) return false;
    c.sign_count = new_count;
    return storage_save_cred(&c);
}

int storage_find_by_rp(const uint8_t rp_id_hash[32], fido_cred_t *out, int max) {
    DIR *d = opendir(g_dir);
    if (!d) return -1;
    int found = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && found < max) {
        if (e->d_name[0] == '.') continue;
        uint8_t cid[CRED_ID_LEN];
        if (hex_decode(e->d_name, cid, CRED_ID_LEN) != 0) continue;
        char path[320];
        snprintf(path, sizeof(path), "%s/%s", g_dir, e->d_name);
        fido_cred_t c;
        if (!load_from_file(path, cid, &c)) continue;
        if (memcmp(c.rp_id_hash, rp_id_hash, 32) == 0) {
            out[found++] = c;
        }
    }
    closedir(d);
    return found;
}

int storage_list_all(fido_cred_t *out, int max) {
    DIR *d = opendir(g_dir);
    if (!d) return -1;
    int found = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && found < max) {
        if (e->d_name[0] == '.') continue;
        uint8_t cid[CRED_ID_LEN];
        if (hex_decode(e->d_name, cid, CRED_ID_LEN) != 0) continue;
        char path[320];
        snprintf(path, sizeof(path), "%s/%s", g_dir, e->d_name);
        if (load_from_file(path, cid, &out[found])) found++;
    }
    closedir(d);
    return found;
}

bool storage_delete(const uint8_t cred_id[CRED_ID_LEN]) {
    char path[320];
    cred_path(cred_id, path, sizeof(path));
    return remove(path) == 0;
}

bool storage_reset(void) {
    DIR *d = opendir(g_dir);
    if (!d) return false;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        char path[320];
        snprintf(path, sizeof(path), "%s/%s", g_dir, e->d_name);
        remove(path);
    }
    closedir(d);
    return true;
}
