#ifndef USB_RESPONDER_FILE_OPS_H
#define USB_RESPONDER_FILE_OPS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <pthread.h>
#include "../fido/third_party/sha256.h"

#define USB_RESPONDER_MAX_UPLOAD_SESSIONS 16u
#define USB_RESPONDER_PATH_MAX_LEN 4096u
#ifndef USB_RESPONDER_UPLOAD_IDLE_MS
#define USB_RESPONDER_UPLOAD_IDLE_MS 300000u
#endif

typedef struct usb_responder_upload_session {
    bool used;
    uint32_t transfer_id;
    FILE* fp;
    dev_t parent_dev;
    ino_t parent_ino;
    int dir_fd;
    int original_fd; /* -1 when BEGIN found no target. */
    int events_fd;
    struct stat original;
    char temp_path[USB_RESPONDER_PATH_MAX_LEN];
    char final_path[USB_RESPONDER_PATH_MAX_LEN];
    uint64_t bytes_written;
    uint64_t synced_bytes;
    uint64_t expires_ms;
    uint64_t token; /* Zero for sequential uploads. */
    sha256_ctx hash;
    size_t last_size;
    uint8_t last_hash[SHA256_DIGEST_SIZE];
    bool apply_perm;
    mode_t file_mode;
} usb_responder_upload_session_t;

typedef enum usb_responder_storage {
    USB_RESPONDER_STORAGE_NAND = 0,
    USB_RESPONDER_STORAGE_SD = 1,
} usb_responder_storage_t;

typedef struct usb_responder_storage_info {
    bool sd_mounted;
    uint64_t nand_total_bytes;
    uint64_t nand_free_bytes;
    uint64_t sd_total_bytes;
    uint64_t sd_free_bytes;
} usb_responder_storage_info_t;

typedef struct usb_responder_file_ops {
    usb_responder_upload_session_t sessions[USB_RESPONDER_MAX_UPLOAD_SESSIONS];
    pthread_mutex_t lock;
    pthread_cond_t changed;
    pthread_t reaper;
    bool stopping;
} usb_responder_file_ops_t;

bool usb_responder_file_ops_init(usb_responder_file_ops_t* ops);
void usb_responder_file_ops_shutdown(usb_responder_file_ops_t* ops);

const char* usb_responder_storage_name(usb_responder_storage_t storage);
bool usb_responder_storage_from_name(const char* name, usb_responder_storage_t* out);
bool usb_responder_storage_info_read(usb_responder_storage_info_t* out);

bool usb_responder_file_begin_upload(
    usb_responder_file_ops_t* ops,
    uint32_t transfer_id,
    const char* relative_path,
    const char* desire_storage,
    const char* perm);
bool usb_responder_file_append_upload_chunk(
    usb_responder_file_ops_t* ops, uint32_t transfer_id, const uint8_t* data, size_t size);
bool usb_responder_file_finish_upload(usb_responder_file_ops_t* ops, uint32_t transfer_id);
bool usb_responder_file_abort_upload(usb_responder_file_ops_t* ops, uint32_t transfer_id);
bool usb_responder_file_begin_checked(usb_responder_file_ops_t* ops, uint32_t id,
    const char* path, const char* storage, const char* perm, uint64_t* token);
bool usb_responder_file_append_checked(usb_responder_file_ops_t* ops, uint32_t id,
    uint64_t token, uint64_t offset, const uint8_t* data, size_t size);
bool usb_responder_file_finish_checked(usb_responder_file_ops_t* ops, uint32_t id,
    uint64_t token, uint64_t size, const uint8_t* hash);
bool usb_responder_file_cancel_checked(usb_responder_file_ops_t* ops, uint32_t id, uint64_t token);
/* Closing the data endpoints releases all slots, even before idle expiry. */
void usb_responder_file_abort_all_uploads(usb_responder_file_ops_t* ops);

/* 打开待下发的文件并返回大小；内容由调用方分块流式读走，用完自行 fclose。 */
bool usb_responder_file_open_read(
    const usb_responder_file_ops_t* ops,
    const char* relative_path,
    FILE** out_fp,
    uint64_t* out_size);
bool usb_responder_file_list(
    const usb_responder_file_ops_t* ops, const char* relative_path, char** out_files, char** out_dirs);

typedef struct usb_responder_stat_info {
    char owner[256];
    char perm[16];
    char size[32];
    char type[16];
} usb_responder_stat_info_t;

bool usb_responder_file_stat(
    const usb_responder_file_ops_t* ops, const char* relative_path, usb_responder_stat_info_t* out);

bool usb_responder_file_delete(
    usb_responder_file_ops_t* ops, const char* relative_path, const char* desire_storage);
bool usb_responder_dir_mkdir(
    usb_responder_file_ops_t* ops, const char* relative_path, bool parents, const char* desire_storage);
bool usb_responder_file_rename(
    usb_responder_file_ops_t* ops,
    const char* from_relative,
    const char* to_relative,
    const char* desire_storage);

#endif
