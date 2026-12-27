#include "file_ops.h"

#include "aio_util.h"
#include "io_utils.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/inotify.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

/* 每写入这么多字节就主动把脏页刷到 NAND。机器只有 ~57MB 内存、NAND 写很慢，
 * 若任由脏页堆到 dirty_ratio（~9MB）触发 balance_dirty_pages，内核会强制 write()
 * 同步回写，而慢 NAND 在 GC/擦除时吞吐塌到近零，单次 write 可卡几百秒，期间不读
 * USB OUT 端点导致上位机超时。主动按 1MB 节奏 fsync 把在途脏数据钳小，让每次停顿
 * 都有界，避免那种无界长停顿。 */
#define USB_RESPONDER_UPLOAD_SYNC_INTERVAL (1u << 20)

/* 上传时给文件系统留出的最小空闲，防止把 NAND 写满到 0 字节导致后续连日志/元数据
 * 都写不进去。按 1MB 的回写节奏做检查，最坏只会侵入储备约 1MB，5MB 足够兜底。 */
#define USB_RESPONDER_UPLOAD_RESERVE_BYTES (5u << 20)

/* 返回该会话目标文件系统当前是否还满足预留空间。无法 statvfs 时放行，避免误杀。 */
static bool upload_reserve_ok(usb_responder_upload_session_t* session) {
    struct statvfs sv;
    int fd = session->fp ? fileno(session->fp) : -1;

    if (fd < 0 || fstatvfs(fd, &sv) != 0) {
        return true;
    }
    return (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize >= USB_RESPONDER_UPLOAD_RESERVE_BYTES;
}

static bool upload_pace_writeback(usb_responder_upload_session_t* session) {
    int fd;
    if (!session->fp || fflush(session->fp) != 0) {
        return false;
    }
    fd = fileno(session->fp);
    if (fd < 0 || fsync(fd) != 0) {
        return false;
    }
    /* 落盘后的页已是干净页，主动让内核回收，避免页缓存在小内存机器上膨胀。
     * POSIX_FADV_DONTNEED 在部分 libc 上是 no-op，但关键的 fsync 已经达成目的。 */
    posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
    return true;
}

static void set_file_error(const char* prefix, const char* path) {
    char msg[512];
    snprintf(msg, sizeof(msg), "%s %s: %s", prefix, path ? path : "", strerror(errno));
    usb_responder_set_last_error(msg);
}

const char* usb_responder_storage_name(usb_responder_storage_t storage) {
    switch (storage) {
    case USB_RESPONDER_STORAGE_NAND:
        return "nand";
    case USB_RESPONDER_STORAGE_SD:
        return "sd";
    default:
        return "unknown";
    }
}

bool usb_responder_storage_from_name(const char* name, usb_responder_storage_t* out) {
    if (!name || !out) {
        return false;
    }
    if (strcmp(name, "nand") == 0) {
        *out = USB_RESPONDER_STORAGE_NAND;
        return true;
    }
    if (strcmp(name, "sd") == 0) {
        *out = USB_RESPONDER_STORAGE_SD;
        return true;
    }
    return false;
}

static bool path_is_storage_root(const char* abs_path) {
    return strcmp(abs_path, "/") == 0 || strcmp(abs_path, "/sd") == 0;
}

static bool path_component_is_dotdot(const char* start, size_t len) {
    return len == 2 && start[0] == '.' && start[1] == '.';
}

static bool path_component_is_dot(const char* start, size_t len) {
    return len == 1 && start[0] == '.';
}

static bool build_path(const char* relative, char* out_path, size_t out_size, usb_responder_storage_t* out_storage) {
    const char* r = relative;
    size_t used = 1;
    bool saw_component = false;
    usb_responder_storage_t storage = USB_RESPONDER_STORAGE_NAND;

    if (!relative || !out_path || out_size < 2) {
        return false;
    }

    out_path[0] = '/';
    out_path[1] = '\0';
    while (*r != '\0') {
        const char* slash = NULL;
        size_t seglen = 0;

        while (*r == '/') {
            ++r;
        }
        if (*r == '\0') {
            break;
        }
        slash = strchr(r, '/');
        seglen = slash ? (size_t)(slash - r) : strlen(r);
        if (path_component_is_dotdot(r, seglen)) {
            usb_responder_set_last_error("path traversal not allowed");
            return false;
        }
        if (!path_component_is_dot(r, seglen)) {
            if (!saw_component && seglen == 2 && r[0] == 's' && r[1] == 'd') {
                storage = USB_RESPONDER_STORAGE_SD;
            }
            if (used + (used > 1 ? 1u : 0u) + seglen >= out_size) {
                usb_responder_set_last_error("path too long");
                return false;
            }
            if (used > 1) {
                out_path[used++] = '/';
            }
            memcpy(out_path + used, r, seglen);
            used += seglen;
            out_path[used] = '\0';
            saw_component = true;
        }
        r = slash ? slash + 1 : "";
    }

    if (out_storage) {
        *out_storage = storage;
    }
    return true;
}

static bool path_storage_matches_desire(usb_responder_storage_t actual, const char* desire_storage) {
    usb_responder_storage_t desired;

    if (!desire_storage || desire_storage[0] == '\0') {
        return true;
    }
    if (!usb_responder_storage_from_name(desire_storage, &desired)) {
        usb_responder_set_last_error("invalid desire_storage");
        return false;
    }
    if (desired != actual) {
        char msg[128];
        snprintf(msg,
                 sizeof(msg),
                 "desire_storage=%s but path is on %s",
                 usb_responder_storage_name(desired),
                 usb_responder_storage_name(actual));
        usb_responder_set_last_error(msg);
        return false;
    }
    return true;
}

static bool ensure_storage_writeable(usb_responder_storage_t storage) {
    if (storage == USB_RESPONDER_STORAGE_SD && !aio_sd_mounted()) {
        usb_responder_set_last_error("sd storage is not mounted on mmc");
        return false;
    }
    return true;
}

static bool parse_perm_octal(const char* perm_str, mode_t* out_mode) {
    char* end = NULL;
    unsigned long val = 0;

    if (!perm_str || perm_str[0] == '\0' || !out_mode) {
        return false;
    }
    val = strtoul(perm_str, &end, 8);
    if (end == perm_str || *end != '\0' || val > 07777u) {
        usb_responder_set_last_error("invalid perm");
        return false;
    }
    *out_mode = (mode_t)(val & 07777u);
    return true;
}

static void storage_statvfs_or_zero(const char* path, uint64_t* total_bytes, uint64_t* free_bytes) {
    struct statvfs sv;

    *total_bytes = 0;
    *free_bytes = 0;
    if (statvfs(path, &sv) != 0) {
        return;
    }
    *total_bytes = (uint64_t)sv.f_blocks * (uint64_t)sv.f_frsize;
    *free_bytes = (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize;
}

static usb_responder_upload_session_t* find_session(usb_responder_file_ops_t* ops, uint32_t transfer_id) {
    for (size_t i = 0; i < USB_RESPONDER_MAX_UPLOAD_SESSIONS; ++i) {
        if (ops->sessions[i].used && ops->sessions[i].transfer_id == transfer_id) {
            return &ops->sessions[i];
        }
    }
    return NULL;
}

static usb_responder_upload_session_t* alloc_session(usb_responder_file_ops_t* ops) {
    for (size_t i = 0; i < USB_RESPONDER_MAX_UPLOAD_SESSIONS; ++i) {
        if (!ops->sessions[i].used) {
            ops->sessions[i].dir_fd = -1;
            ops->sessions[i].original_fd = -1;
            ops->sessions[i].events_fd = -1;
            ops->sessions[i].used = true;
            return &ops->sessions[i];
        }
    }
    return NULL;
}

static void *reap_uploads(void *arg);

bool usb_responder_file_ops_init(usb_responder_file_ops_t* ops) {
    if (!ops) {
        usb_responder_set_last_error("invalid file ops");
        return false;
    }
    memset(ops, 0, sizeof(*ops));
    pthread_condattr_t attr;
    if (pthread_condattr_init(&attr)) return false;
    int rc = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    if (!rc) rc = pthread_cond_init(&ops->changed, &attr);
    pthread_condattr_destroy(&attr);
    if (rc) return false;
    if (!pthread_mutex_init(&ops->lock, NULL)) {
        if (!aio_thread_create(&ops->reaper, reap_uploads, ops, 32768)) return true;
        pthread_mutex_destroy(&ops->lock);
    }
    pthread_cond_destroy(&ops->changed);
    return false;
}

bool usb_responder_storage_info_read(usb_responder_storage_info_t* out) {
    if (!out) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    storage_statvfs_or_zero("/", &out->nand_total_bytes, &out->nand_free_bytes);
    out->sd_mounted = aio_sd_mounted();
    if (out->sd_mounted) {
        storage_statvfs_or_zero("/sd", &out->sd_total_bytes, &out->sd_free_bytes);
    }
    return true;
}

static bool same_inode(const struct stat *a, const struct stat *b) {
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

/* Keep the inode pinned until cleanup or publication. A path may have
 * been removed and reused, including after an SD mount change. */
static const char *leaf_name(const char *path) {
    return strrchr(path, '/') + 1;
}

static bool upload_file_at(int dir, const char *name, int fd) {
    struct stat file, current;
    return fd >= 0 && !fstat(fd, &file) &&
           !fstatat(dir, name, &current, AT_SYMLINK_NOFOLLOW) &&
           S_ISREG(current.st_mode) && same_inode(&file, &current);
}

static bool owns_upload(const usb_responder_upload_session_t *s, int fd) {
    return upload_file_at(s->dir_fd, leaf_name(s->temp_path), fd);
}

static void release_upload(usb_responder_upload_session_t *s) {
    if (s->events_fd >= 0) close(s->events_fd);
    if (s->original_fd >= 0) close(s->original_fd);
    if (s->dir_fd >= 0) close(s->dir_fd);
    memset(s, 0, sizeof(*s));
}

static void discard_upload(usb_responder_upload_session_t *session) {
    if (session->fp) {
        if (owns_upload(session, fileno(session->fp)))
            unlinkat(session->dir_fd, leaf_name(session->temp_path), 0);
        fclose(session->fp);
    }
    release_upload(session);
}

static uint64_t monotonic_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static uint64_t expire_uploads(usb_responder_file_ops_t *ops) {
    uint64_t now = monotonic_ms(), next = UINT64_MAX;
    for (size_t i = 0; i < USB_RESPONDER_MAX_UPLOAD_SESSIONS; ++i) {
        usb_responder_upload_session_t *s = &ops->sessions[i];
        if (!s->used) continue;
        if (s->expires_ms <= now) discard_upload(s);
        else if (s->expires_ms < next) next = s->expires_ms;
    }
    return next;
}

/* FunctionFS may block inside read() even after poll() reported readiness.
 * Reclaim abandoned uploads independently of the arrival of the next frame. */
static void *reap_uploads(void *arg) {
    usb_responder_file_ops_t *ops = arg;
    pthread_mutex_lock(&ops->lock);
    while (!ops->stopping) {
        uint64_t next = expire_uploads(ops);
        if (next == UINT64_MAX) {
            pthread_cond_wait(&ops->changed, &ops->lock);
        } else {
            struct timespec until = {next / 1000, (next % 1000) * 1000000};
            pthread_cond_timedwait(&ops->changed, &ops->lock, &until);
        }
    }
    pthread_mutex_unlock(&ops->lock);
    return NULL;
}

/* An upload reserves directory entries, including a target that may not
 * exist yet. Comparing whole paths misses symlinks and bind mounts. */
static bool upload_parent(char *path, struct stat *parent) {
    char *leaf = strrchr(path, '/') + 1;
    char first = *leaf;
    *leaf = '\0';
    int rc = stat(path, parent);
    *leaf = first;
    if (rc) set_file_error("stat parent", path);
    return rc == 0;
}

static bool same_upload_name(const char *path, const char *reserved) {
    const char *a = strrchr(path, '/') + 1;
    const char *b = strrchr(reserved, '/') + 1;
    if (strncmp(reserved, "/sd/", 4) && strncmp(path, "/sd/", 4)) return !strcmp(a, b);
    /* The SD volume uses VFAT. Its lookup also ignores trailing dots. */
    size_t n = strlen(a), m = strlen(b);
    while (n && a[n - 1] == '.') --n;
    while (m && b[m - 1] == '.') --m;
    return n == m && !strncasecmp(a, b, n);
}

static bool in_parent_chain(char *dir, const struct stat *entry) {
    while (*dir) {
        struct stat st;
        if (!lstat(dir, &st) && same_inode(&st, entry)) return true;
        *strrchr(dir, '/') = '\0';
    }
    return false;
}

/* Protect both the symlinks used to reach the staging directory and the
 * actual directories containing it. Check before deleting any children. */
static bool upload_ancestor(const struct stat *entry, const char *path) {
    if (!S_ISDIR(entry->st_mode) && !S_ISLNK(entry->st_mode)) return false;
    char dir[USB_RESPONDER_PATH_MAX_LEN];
    size_t len = strrchr(path, '/') - path;
    if (!len) return false;
    memcpy(dir, path, len);
    dir[len] = '\0';
    char *resolved = S_ISDIR(entry->st_mode) ? realpath(dir, NULL) : NULL;
    bool found = in_parent_chain(dir, entry) ||
                 (S_ISDIR(entry->st_mode) && (!resolved || in_parent_chain(resolved, entry)));
    free(resolved);
    return found;
}

static bool upload_path_busy(const usb_responder_file_ops_t *ops, const char *path,
                             const struct stat *parent, bool reserving_target) {
    struct stat entry;
    bool existing = !lstat(path, &entry);
    for (size_t i = 0; i < USB_RESPONDER_MAX_UPLOAD_SESSIONS; ++i) {
        const usb_responder_upload_session_t *s = &ops->sessions[i];
        if (!s->fp) continue;
        if (!strcmp(path, s->final_path) || !strcmp(path, s->temp_path)) return true;
        bool same_dir = s->parent_dev == parent->st_dev && s->parent_ino == parent->st_ino;
        if (same_dir && (same_upload_name(path, s->final_path) ||
                         same_upload_name(path, s->temp_path))) return true;
        struct stat file;
        if (existing && (upload_ancestor(&entry, s->final_path) ||
                         (!fstat(fileno(s->fp), &file) && same_inode(&file, &entry)))) return true;
        /* A pending replacement of a symlink also conflicts with a later
         * upload through that link. VFAT can name an existing target via 8.3. */
        bool check_alias = same_dir && existing && !strncmp(s->final_path, "/sd/", 4);
        if ((reserving_target || check_alias) && !lstat(s->final_path, &file)) {
            if (reserving_target && upload_ancestor(&file, path)) return true;
            if (check_alias && same_inode(&file, &entry)) return true;
        }
    }
    return false;
}

/* Keep the parent and the old inode pinned across requests. A one-shot
 * inotify event also detects same-size rewrites with restored mtime. */
static bool bind_upload(usb_responder_upload_session_t *s, bool checked) {
    char *name = strrchr(s->final_path, '/') + 1;
    char first = *name;
    *name = '\0';
    s->dir_fd = open(s->final_path, O_DIRECTORY | O_PATH | O_CLOEXEC);
    *name = first;
    struct stat parent;
    if (s->dir_fd < 0 || fstat(s->dir_fd, &parent)) return false;
    if (parent.st_dev != s->parent_dev || parent.st_ino != s->parent_ino) {
        errno = ESTALE;
        return false;
    }
    if (!checked) return true;
    s->original_fd = openat(s->dir_fd, name, O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (s->original_fd < 0) return errno == ENOENT;
    if (fstat(s->original_fd, &s->original)) return false;
    if (!S_ISREG(s->original.st_mode)) {
        errno = EINVAL;
        return false;
    }
    s->events_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (s->events_fd < 0) return false;
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/fd/%d", s->original_fd);
    return inotify_add_watch(s->events_fd, path, IN_ONESHOT | IN_MODIFY |
                             IN_ATTRIB | IN_CLOSE_WRITE | IN_DELETE_SELF) >= 0;
}

static bool open_upload(usb_responder_file_ops_t *ops, usb_responder_upload_session_t *session,
                        const struct stat *parent) {
    const char *slash = strrchr(session->final_path, '/');
    size_t prefix = (size_t)(slash + 1 - session->final_path);
    if (prefix + sizeof(".epass-usb-0123456789abcdef") > sizeof(session->temp_path)) {
        errno = ENAMETOOLONG;
        return false;
    }
    memcpy(session->temp_path, session->final_path, prefix);
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        unsigned long long random;
        if (getrandom(&random, sizeof(random), 0) != sizeof(random))
            return false;
        snprintf(session->temp_path + prefix, sizeof(session->temp_path) - prefix,
                 ".epass-usb-%016llx", random);
        if (same_upload_name(session->temp_path, session->final_path) ||
            upload_path_busy(ops, session->temp_path, parent, false)) continue;
        int fd = openat(session->dir_fd, leaf_name(session->temp_path),
                        O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0666);
        if (fd < 0) {
            if (errno == EEXIST) continue;
            return false;
        }
        session->fp = fdopen(fd, "wb");
        if (session->fp) return true;
        int error = errno;
        if (owns_upload(session, fd)) unlinkat(session->dir_fd, leaf_name(session->temp_path), 0);
        close(fd);
        errno = error;
        return false;
    }
    errno = EEXIST;
    return false;
}

void usb_responder_file_abort_all_uploads(usb_responder_file_ops_t* ops) {
    if (!ops) {
        return;
    }
    pthread_mutex_lock(&ops->lock);
    for (size_t i = 0; i < USB_RESPONDER_MAX_UPLOAD_SESSIONS; ++i) {
        if (ops->sessions[i].used) {
            discard_upload(&ops->sessions[i]);
        }
    }
    pthread_mutex_unlock(&ops->lock);
}

void usb_responder_file_ops_shutdown(usb_responder_file_ops_t* ops) {
    if (!ops) return;
    pthread_mutex_lock(&ops->lock);
    ops->stopping = true;
    pthread_cond_signal(&ops->changed);
    pthread_mutex_unlock(&ops->lock);
    pthread_join(ops->reaper, NULL);
    usb_responder_file_abort_all_uploads(ops);
    pthread_cond_destroy(&ops->changed);
    pthread_mutex_destroy(&ops->lock);
}

static bool begin_upload(
    usb_responder_file_ops_t* ops,
    uint32_t transfer_id,
    const char* relative_path,
    const char* desire_storage,
    const char* perm,
    bool checked) {
    usb_responder_upload_session_t* session = NULL;
    usb_responder_storage_t storage = USB_RESPONDER_STORAGE_NAND;

    if (!ops || !relative_path) {
        usb_responder_set_last_error("invalid upload session");
        return false;
    }
    /* 上次上传未完成时客户端常会带着同一 transfer_id 重试 BEGIN；先清理残留会话。 */
    session = find_session(ops, transfer_id);
    if (session) discard_upload(session);
    session = alloc_session(ops);
    if (!session) {
        usb_responder_set_last_error("no free upload session");
        return false;
    }
    session->apply_perm = false;
    session->file_mode = 0644;
    if (perm != NULL && perm[0] != '\0') {
        if (!parse_perm_octal(perm, &session->file_mode)) {
            session->used = false;
            return false;
        }
        session->apply_perm = true;
    }
    if (!build_path(relative_path, session->final_path, sizeof(session->final_path), &storage) ||
        !path_storage_matches_desire(storage, desire_storage) || !ensure_storage_writeable(storage)) {
        session->used = false;
        return false;
    }
    if (strlen(relative_path) >= USB_RESPONDER_PATH_MAX_LEN) {
        session->used = false;
        usb_responder_set_last_error("relative path too long");
        return false;
    }
    struct stat parent;
    if (!upload_parent(session->final_path, &parent)) {
        session->used = false;
        return false;
    }
    if (upload_path_busy(ops, session->final_path, &parent, true)) {
        usb_responder_set_last_error("upload target busy");
        session->used = false;
        return false;
    }
    session->parent_dev = parent.st_dev;
    session->parent_ino = parent.st_ino;
    if (!bind_upload(session, checked)) {
        set_file_error("bind upload", session->final_path);
        release_upload(session);
        return false;
    }
    if (!open_upload(ops, session, &parent)) {
        set_file_error("create upload", session->final_path);
        release_upload(session);
        return false;
    }
    /* 开局就没空间的话直接拒，别等写了 1MB 才发现。 */
    if (!upload_reserve_ok(session)) {
        usb_responder_set_last_error("insufficient storage: keep 5MB free");
        discard_upload(session);
        return false;
    }
    session->transfer_id = transfer_id;
    session->bytes_written = 0;
    session->synced_bytes = 0;
    session->expires_ms = monotonic_ms() + USB_RESPONDER_UPLOAD_IDLE_MS;
    pthread_cond_signal(&ops->changed);
    return true;
}

bool usb_responder_file_begin_checked(usb_responder_file_ops_t *ops, uint32_t id,
    const char *path, const char *storage, const char *perm, uint64_t *token) {
    uint64_t nonce = 0;
    if (!ops) return false;
    if (token && (getrandom(&nonce, sizeof(nonce), 0) != sizeof(nonce) || !nonce)) {
        usb_responder_set_last_error("cannot allocate upload token");
        return false;
    }
    pthread_mutex_lock(&ops->lock);
    expire_uploads(ops);
    bool ok = begin_upload(ops, id, path, storage, perm, token != NULL);
    if (ok && token) {
        usb_responder_upload_session_t *s = find_session(ops, id);
        *token = s->token = nonce;
        sha256_init(&s->hash);
    }
    pthread_mutex_unlock(&ops->lock);
    return ok;
}

bool usb_responder_file_begin_upload(usb_responder_file_ops_t *ops, uint32_t id,
    const char *path, const char *storage, const char *perm) {
    return usb_responder_file_begin_checked(ops, id, path, storage, perm, NULL);
}

static bool append_upload(usb_responder_file_ops_t* ops, uint32_t transfer_id,
    uint64_t token, uint64_t offset, const uint8_t* data, size_t size) {
    usb_responder_upload_session_t* session = NULL;
    if (!ops || !data || size == 0) {
        usb_responder_set_last_error("invalid upload chunk");
        return false;
    }
    session = find_session(ops, transfer_id);
    if (!session || !session->fp || session->token != token) {
        usb_responder_set_last_error("upload session not found");
        return false;
    }
    if (token && offset != session->bytes_written) {
        if (size == session->last_size && offset == session->bytes_written - size) {
            uint8_t digest[SHA256_DIGEST_SIZE];
            sha256(data, size, digest);
            if (!memcmp(digest, session->last_hash, sizeof(digest))) {
                session->expires_ms = monotonic_ms() + USB_RESPONDER_UPLOAD_IDLE_MS;
                return true;
            }
        }
        usb_responder_set_last_error("upload offset or data mismatch");
        return false;
    }
    if (fwrite(data, 1, size, session->fp) != size) {
        set_file_error("fwrite", session->temp_path);
        /* 写失败（多半 ENOSPC）后这个会话救不回来了；不清理的话槽会漏光，
         * 16 个之后所有 BEGIN 都报 no free upload session。 */
        discard_upload(session);
        return false;
    }
    session->bytes_written += size;
    if (token) {
        sha256_update(&session->hash, data, size);
        sha256(data, size, session->last_hash);
        session->last_size = size;
    }
    if (session->bytes_written - session->synced_bytes >= USB_RESPONDER_UPLOAD_SYNC_INTERVAL) {
        if (!upload_pace_writeback(session)) {
            set_file_error("sync upload", session->temp_path);
            discard_upload(session);
            return false;
        }
        session->synced_bytes = session->bytes_written;
        /* 回写后空闲已是真实值，跌破储备就整段作废，避免把设备写爆。 */
        if (!upload_reserve_ok(session)) {
            usb_responder_set_last_error("insufficient storage: keep 5MB free");
            discard_upload(session);
            return false;
        }
    }
    session->expires_ms = monotonic_ms() + USB_RESPONDER_UPLOAD_IDLE_MS;
    return true;
}

bool usb_responder_file_append_checked(usb_responder_file_ops_t *ops, uint32_t id,
    uint64_t token, uint64_t offset, const uint8_t *data, size_t size) {
    if (!ops) return false;
    pthread_mutex_lock(&ops->lock);
    expire_uploads(ops);
    bool ok = append_upload(ops, id, token, offset, data, size);
    pthread_mutex_unlock(&ops->lock);
    return ok;
}

bool usb_responder_file_append_upload_chunk(usb_responder_file_ops_t *ops,
    uint32_t id, const uint8_t *data, size_t size) {
    return usb_responder_file_append_checked(ops, id, 0, 0, data, size);
}

static bool same_time(struct timespec a, struct timespec b) {
    return a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec;
}

static bool original_unchanged(const usb_responder_upload_session_t *s,
                               const char *name, bool moved) {
    const struct stat *a = &s->original;
    struct stat b;
    struct pollfd watch = {.fd = s->events_fd, .events = POLLIN};
    /* Moving the old file can change ctime, but must not change mtime. */
    return !fstatat(s->dir_fd, name, &b, AT_SYMLINK_NOFOLLOW) && same_inode(a, &b) &&
           a->st_mode == b.st_mode && a->st_size == b.st_size &&
           a->st_uid == b.st_uid && a->st_gid == b.st_gid && a->st_nlink == b.st_nlink &&
           same_time(a->st_mtim, b.st_mtim) && (moved || same_time(a->st_ctim, b.st_ctim)) &&
           poll(&watch, 1, 0) == 0;
}

static bool upload_recovery(const char *saved) {
    char message[128];
    snprintf(message, sizeof(message), "upload recovery required: %s", saved);
    usb_responder_set_last_error(message);
    return false;
}

static bool upload_parent_matches(usb_responder_upload_session_t *s) {
    struct stat parent;
    return upload_parent(s->final_path, &parent) && parent.st_dev == s->parent_dev &&
           parent.st_ino == s->parent_ino;
}

static bool published_at_request(usb_responder_upload_session_t *s, int guard) {
    /* The directory fd follows an external rename. Resolve the requested
     * name again, including the leaf, before discarding the original. */
    return upload_parent_matches(s) && upload_file_at(AT_FDCWD, s->final_path, guard);
}

/* A sequential overwrite was a single, continuously visible rename. Exchange
 * keeps that property and retains the previous file until the path checks pass. */
static bool exchange_upload(usb_responder_upload_session_t *s, int guard,
                            const struct stat *before) {
    const int dir = s->dir_fd;
    const char *target = leaf_name(s->final_path);
    const char *stage = leaf_name(s->temp_path);
    if (S_ISDIR(before->st_mode)) {
        errno = EISDIR;
        set_file_error("finish upload", s->final_path);
        return false;
    }
    if (renameat2(dir, stage, dir, target, RENAME_EXCHANGE)) {
        set_file_error("exchange upload", s->final_path);
        return false;
    }
    struct stat prior;
    if (fstatat(dir, stage, &prior, AT_SYMLINK_NOFOLLOW) || !same_inode(before, &prior))
        return upload_recovery(stage);
    if (!published_at_request(s, guard)) {
        if (!upload_file_at(dir, target, guard) ||
            renameat2(dir, stage, dir, target, RENAME_EXCHANGE) || !owns_upload(s, guard))
            return upload_recovery(stage);
        usb_responder_set_last_error("upload target changed");
        return false;
    }
    if (unlinkat(dir, stage, 0)) return upload_recovery(stage);
    if (!published_at_request(s, guard)) return upload_recovery("check upload location");
    return true;
}

static bool publish_upload(usb_responder_upload_session_t *s, int guard) {
    const int dir = s->dir_fd;
    const char *target = leaf_name(s->final_path);
    const char *stage = leaf_name(s->temp_path);
    if (!upload_parent_matches(s) || !owns_upload(s, guard)) {
        usb_responder_set_last_error("upload target changed");
        return false;
    }
    if (!s->token) {
        struct stat before;
        if (!fstatat(dir, target, &before, AT_SYMLINK_NOFOLLOW))
            return exchange_upload(s, guard, &before);
        if (errno != ENOENT) {
            set_file_error("stat upload target", s->final_path);
            return false;
        }
    }

    /* Linux has no rename-if-inode operation. Claim the actual entry,
     * verify what moved, then publish only into a still vacant name.
     * Never replace a concurrent creator, even on the recovery path. */
    char saved[48];
    const bool replacing = s->original_fd >= 0;
    if (replacing) {
        if (!original_unchanged(s, target, false)) {
            usb_responder_set_last_error("upload target changed");
            return false;
        }
        unsigned long long suffix;
        if (getrandom(&suffix, sizeof(suffix), 0) != sizeof(suffix)) {
            usb_responder_set_last_error("cannot allocate recovery name");
            return false;
        }
        snprintf(saved, sizeof(saved), ".epass-saved-%016llx", suffix);
        if (renameat2(dir, target, dir, saved, RENAME_NOREPLACE)) {
            if (errno == ENOENT) usb_responder_set_last_error("upload target changed");
            else set_file_error("reserve upload target", s->final_path);
            return false;
        }
    }
    int error = 0;
    if ((replacing && !original_unchanged(s, saved, true)) ||
        !upload_parent_matches(s) || !owns_upload(s, guard))
        error = ESTALE;
    else if (renameat2(dir, stage, dir, target, RENAME_NOREPLACE))
        error = errno;
    else if (!published_at_request(s, guard)) {
        /* Retract only our publication into the still vacant staging slot.
         * Leave conflicting entries intact for manual reconciliation. */
        if (!upload_file_at(dir, target, guard) ||
            renameat2(dir, target, dir, stage, RENAME_NOREPLACE) || !owns_upload(s, guard))
            return upload_recovery(replacing ? saved : "check upload location");
        error = ESTALE;
    }
    if (error) {
        if (replacing && renameat2(dir, saved, dir, target, RENAME_NOREPLACE))
            return upload_recovery(saved);
        if (error == EEXIST || error == ESTALE) {
            usb_responder_set_last_error("upload target changed");
        } else {
            errno = error;
            set_file_error("publish upload", s->final_path);
        }
        return false;
    }
    /* A writer with the old file open may have changed it during publication. */
    if (replacing && (!original_unchanged(s, saved, true) || unlinkat(dir, saved, 0)))
        return upload_recovery(saved);
    if (replacing && !published_at_request(s, guard))
        return upload_recovery("check upload location");
    return true;
}

static bool finish_upload(usb_responder_file_ops_t* ops, uint32_t transfer_id,
    uint64_t token, uint64_t size, const uint8_t *hash) {
    usb_responder_upload_session_t* session = NULL;
    if (!ops) {
        usb_responder_set_last_error("invalid file ops");
        return false;
    }
    session = find_session(ops, transfer_id);
    if (!session || session->token != token) {
        usb_responder_set_last_error("upload session not found");
        return false;
    }
    if (token) {
        uint8_t digest[SHA256_DIGEST_SIZE];
        sha256_final(&session->hash, digest);
        if (!hash || size != session->bytes_written || memcmp(hash, digest, sizeof(digest))) {
            usb_responder_set_last_error("upload size or digest mismatch");
            discard_upload(session);
            return false;
        }
    }
    FILE *fp = session->fp;
    /* Only publish the inode we opened. Keep a descriptor through fclose
     * so failure cleanup can distinguish a replacement at the old name. */
    if (!fp || fflush(fp) || (session->apply_perm && fchmod(fileno(fp), session->file_mode)) ||
        fsync(fileno(fp))) {
        set_file_error("prepare upload", session->temp_path);
        discard_upload(session);
        return false;
    }
    int guard = fcntl(fileno(fp), F_DUPFD_CLOEXEC, 0);
    if (guard < 0) {
        set_file_error("pin upload", session->temp_path);
        discard_upload(session);
        return false;
    }
    bool ok = fclose(fp) == 0;
    session->fp = NULL;
    if (!ok) set_file_error("close upload", session->temp_path);
    else ok = publish_upload(session, guard);
    if (!ok && owns_upload(session, guard))
        unlinkat(session->dir_fd, leaf_name(session->temp_path), 0);
    close(guard);
    release_upload(session);
    return ok;
}

bool usb_responder_file_finish_checked(usb_responder_file_ops_t *ops, uint32_t id,
    uint64_t token, uint64_t size, const uint8_t *hash) {
    if (!ops) return false;
    pthread_mutex_lock(&ops->lock);
    expire_uploads(ops);
    bool ok = finish_upload(ops, id, token, size, hash);
    pthread_mutex_unlock(&ops->lock);
    return ok;
}

bool usb_responder_file_finish_upload(usb_responder_file_ops_t *ops, uint32_t id) {
    return usb_responder_file_finish_checked(ops, id, 0, 0, NULL);
}

bool usb_responder_file_cancel_checked(usb_responder_file_ops_t *ops, uint32_t id, uint64_t token) {
    if (!ops) return false;
    pthread_mutex_lock(&ops->lock);
    expire_uploads(ops);
    usb_responder_upload_session_t *s = find_session(ops, id);
    bool ok = s && s->token == token;
    if (ok) discard_upload(s);
    else usb_responder_set_last_error("upload session not found");
    pthread_mutex_unlock(&ops->lock);
    return ok;
}

bool usb_responder_file_abort_upload(usb_responder_file_ops_t *ops, uint32_t id) {
    return usb_responder_file_cancel_checked(ops, id, 0);
}

bool usb_responder_file_open_read(
    const usb_responder_file_ops_t* ops,
    const char* relative_path,
    FILE** out_fp,
    uint64_t* out_size) {
    char path[USB_RESPONDER_PATH_MAX_LEN];
    struct stat st;
    FILE* fp = NULL;

    if (!ops || !relative_path || !out_fp || !out_size) {
        return false;
    }
    *out_fp = NULL;
    *out_size = 0;
    if (!build_path(relative_path, path, sizeof(path), NULL)) {
        return false;
    }
    fp = fopen(path, "rb");
    if (!fp) {
        set_file_error("fopen", path);
        return false;
    }
    if (fstat(fileno(fp), &st) != 0) {
        set_file_error("fstat", path);
        fclose(fp);
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        usb_responder_set_last_error("not a regular file");
        fclose(fp);
        return false;
    }
    *out_fp = fp;
    *out_size = (uint64_t)st.st_size;
    return true;
}

static bool list_append_line(char** text, size_t* used, size_t* cap, const char* name) {
    size_t n = strlen(name) + 1;
    if (*used + n + 1 > *cap) {
        size_t new_cap = (*cap == 0) ? 256u : *cap;
        while (new_cap < *used + n + 1) {
            new_cap *= 2u;
        }
        char* next = (char*)realloc(*text, new_cap);
        if (!next) {
            return false;
        }
        *text = next;
        *cap = new_cap;
    }
    memcpy(*text + *used, name, n - 1);
    (*text)[*used + n - 1] = '\n';
    *used += n;
    return true;
}

static char* list_finalize(char* text, size_t used) {
    if (!text) {
        return (char*)calloc(1, 1);
    }
    text[used] = '\0';
    return text;
}

bool usb_responder_file_list(
    const usb_responder_file_ops_t* ops, const char* relative_path, char** out_files, char** out_dirs) {
    DIR* dir = NULL;
    struct dirent* de = NULL;
    char dirpath[USB_RESPONDER_PATH_MAX_LEN];
    char* files = NULL;
    char* dirs = NULL;
    size_t fu = 0, fc = 0, du = 0, dc = 0;

    if (!ops || !relative_path || !out_files || !out_dirs) {
        return false;
    }
    *out_files = NULL;
    *out_dirs = NULL;
    if (!build_path(relative_path, dirpath, sizeof(dirpath), NULL)) {
        return false;
    }
    dir = opendir(dirpath);
    if (!dir) {
        return false;
    }
    while ((de = readdir(dir)) != NULL) {
        char child[USB_RESPONDER_PATH_MAX_LEN];
        struct stat st;
        int n = 0;

        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        n = snprintf(child, sizeof(child), "%s/%s", dirpath, de->d_name);
        if (n <= 0 || (size_t)n >= sizeof(child)) {
            closedir(dir);
            free(files);
            free(dirs);
            usb_responder_set_last_error("path too long");
            return false;
        }
        if (lstat(child, &st) != 0) {
            set_file_error("lstat", child);
            closedir(dir);
            free(files);
            free(dirs);
            return false;
        }
        if (S_ISDIR(st.st_mode)) {
            if (!list_append_line(&dirs, &du, &dc, de->d_name)) {
                closedir(dir);
                free(files);
                free(dirs);
                usb_responder_set_last_error("oom");
                return false;
            }
        } else {
            if (!list_append_line(&files, &fu, &fc, de->d_name)) {
                closedir(dir);
                free(files);
                free(dirs);
                usb_responder_set_last_error("oom");
                return false;
            }
        }
    }
    closedir(dir);

    *out_files = list_finalize(files, fu);
    *out_dirs = list_finalize(dirs, du);
    if (!*out_files || !*out_dirs) {
        free(*out_files);
        free(*out_dirs);
        *out_files = NULL;
        *out_dirs = NULL;
        usb_responder_set_last_error("oom");
        return false;
    }
    return true;
}

/* The package manager atomically switches live/ and leaves the public
 * catalog as a fixed relative link. FILE_GET opens its target. Report the
 * same data size to hosts deciding whether a ranged transfer is needed. */
#ifndef EPASS_PACKAGES_RUN
#define EPASS_PACKAGES_RUN "/run/epass-packages"
#endif

static bool stat_download(const char* path, struct stat* st) {
    if (lstat(path, st) != 0) {
        set_file_error("lstat", path);
        return false;
    }
    if (!S_ISLNK(st->st_mode) || strcmp(path, EPASS_PACKAGES_RUN "/catalog.json") != 0) {
        return true;
    }
    static const char target[] = "live/catalog.json";
    char value[sizeof(target)];
    ssize_t len = readlink(path, value, sizeof(value));
    if (len < 0) {
        set_file_error("readlink", path);
        return false;
    }
    if (len != (ssize_t)sizeof(target) - 1 || memcmp(value, target, sizeof(target) - 1) != 0) {
        return true;
    }
    int live = open(EPASS_PACKAGES_RUN "/live", O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_RDONLY);
    if (live < 0) {
        set_file_error("open live", path);
        return false;
    }
    int rc = fstatat(live, "catalog.json", st, AT_SYMLINK_NOFOLLOW);
    if (rc < 0) {
        set_file_error("stat catalog", path);
    }
    close(live);
    return rc == 0;
}

bool usb_responder_file_stat(
    const usb_responder_file_ops_t* ops, const char* relative_path, usb_responder_stat_info_t* out) {
    char path[USB_RESPONDER_PATH_MAX_LEN];
    struct stat st;
    char userbuf[128];
    char groupbuf[128];
    struct passwd pws;
    struct passwd* pw_ptr = NULL;
    char pwbuf[4096];
    struct group grs;
    struct group* gr_ptr = NULL;
    char grbuf[4096];

    if (!ops || !relative_path || !out) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    if (!build_path(relative_path, path, sizeof(path), NULL)) {
        return false;
    }
    if (!stat_download(path, &st)) {
        return false;
    }

    if (getpwuid_r(st.st_uid, &pws, pwbuf, sizeof(pwbuf), &pw_ptr) != 0 || pw_ptr == NULL) {
        snprintf(userbuf, sizeof(userbuf), "%u", (unsigned)st.st_uid);
    } else {
        snprintf(userbuf, sizeof(userbuf), "%s", pw_ptr->pw_name);
    }
    if (getgrgid_r(st.st_gid, &grs, grbuf, sizeof(grbuf), &gr_ptr) != 0 || gr_ptr == NULL) {
        snprintf(groupbuf, sizeof(groupbuf), "%u", (unsigned)st.st_gid);
    } else {
        snprintf(groupbuf, sizeof(groupbuf), "%s", gr_ptr->gr_name);
    }
    snprintf(out->owner, sizeof(out->owner), "%s:%s", userbuf, groupbuf);
    snprintf(out->perm, sizeof(out->perm), "%04o", (unsigned)(st.st_mode & 07777));
    snprintf(out->size, sizeof(out->size), "%llu", (unsigned long long)st.st_size);
    if (S_ISREG(st.st_mode)) {
        snprintf(out->type, sizeof(out->type), "file");
    } else if (S_ISDIR(st.st_mode)) {
        snprintf(out->type, sizeof(out->type), "dir");
    } else if (S_ISLNK(st.st_mode)) {
        snprintf(out->type, sizeof(out->type), "link");
    } else {
        snprintf(out->type, sizeof(out->type), "other");
    }
    return true;
}

/* Called under the upload lock, including both ends of a rename. */
static bool can_mutate_path(usb_responder_file_ops_t *ops, char *path) {
    struct stat parent;
    if (!upload_parent(path, &parent)) return false;
    bool busy = upload_path_busy(ops, path, &parent, false);
    if (busy) usb_responder_set_last_error("upload target busy");
    return !busy;
}

static bool remove_path_recursive(const char* abs_path) {
    struct stat st;

    if (lstat(abs_path, &st) != 0) {
        set_file_error("lstat", abs_path);
        return false;
    }
    if (S_ISDIR(st.st_mode)) {
        DIR* d = opendir(abs_path);
        struct dirent* de = NULL;
        if (!d) {
            set_file_error("opendir", abs_path);
            return false;
        }
        while ((de = readdir(d)) != NULL) {
            /* 递归函数：4KB 路径放堆上，小线程栈（见内存预算）撑不住每层 4KB */
            char* child = NULL;
            int n = 0;
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
                continue;
            }
            child = malloc(USB_RESPONDER_PATH_MAX_LEN);
            if (!child) {
                closedir(d);
                usb_responder_set_last_error("out of memory");
                return false;
            }
            n = snprintf(child, USB_RESPONDER_PATH_MAX_LEN, "%s/%s", abs_path, de->d_name);
            if (n <= 0 || (size_t)n >= USB_RESPONDER_PATH_MAX_LEN) {
                free(child);
                closedir(d);
                usb_responder_set_last_error("path too long");
                return false;
            }
            if (!remove_path_recursive(child)) {
                free(child);
                closedir(d);
                return false;
            }
            free(child);
        }
        closedir(d);
        if (rmdir(abs_path) != 0) {
            set_file_error("rmdir", abs_path);
            return false;
        }
        return true;
    }
    if (unlink(abs_path) != 0) {
        set_file_error("unlink", abs_path);
        return false;
    }
    return true;
}

bool usb_responder_file_delete(
    usb_responder_file_ops_t* ops, const char* relative_path, const char* desire_storage) {
    char path[USB_RESPONDER_PATH_MAX_LEN];
    usb_responder_storage_t storage = USB_RESPONDER_STORAGE_NAND;
    if (!ops || !relative_path) {
        return false;
    }
    if (!build_path(relative_path, path, sizeof(path), &storage) ||
        !path_storage_matches_desire(storage, desire_storage) || !ensure_storage_writeable(storage)) {
        return false;
    }
    if (path_is_storage_root(path)) {
        usb_responder_set_last_error("refusing to delete storage root");
        return false;
    }
    pthread_mutex_lock(&ops->lock);
    bool ok = can_mutate_path(ops, path) && remove_path_recursive(path);
    pthread_mutex_unlock(&ops->lock);
    return ok;
}

/* mkdir -p may traverse a directory used by an upload. Only a new
 * directory entry can take the place reserved for an unpublished file. */
static bool mkdir_component(usb_responder_file_ops_t *ops, char *path, bool parents) {
    struct stat st;
    if (parents && !stat(path, &st)) {
        if (S_ISDIR(st.st_mode)) return true;
        usb_responder_set_last_error("path exists and is not a directory");
        return false;
    }
    if (!can_mutate_path(ops, path)) return false;
    if (mkdir(path, 0755) == 0) return true;
    if (parents && errno == EEXIST && !stat(path, &st) && S_ISDIR(st.st_mode)) return true;
    set_file_error("mkdir", path);
    return false;
}

bool usb_responder_dir_mkdir(
    usb_responder_file_ops_t* ops, const char* relative_path, bool parents, const char* desire_storage) {
    char path[USB_RESPONDER_PATH_MAX_LEN];
    usb_responder_storage_t storage = USB_RESPONDER_STORAGE_NAND;

    if (!ops || !relative_path) {
        return false;
    }
    if (!build_path(relative_path, path, sizeof(path), &storage) ||
        !path_storage_matches_desire(storage, desire_storage) || !ensure_storage_writeable(storage)) {
        return false;
    }

    /* build_path already normalized separators and removed dot components. */
    pthread_mutex_lock(&ops->lock);
    char *part = path + 1;
    bool ok;
    do {
        char *slash = parents ? strchr(part, '/') : NULL;
        if (slash) *slash = '\0';
        ok = mkdir_component(ops, path, parents);
        if (!slash) break;
        *slash = '/';
        part = slash + 1;
    } while (ok);
    pthread_mutex_unlock(&ops->lock);
    return ok;
}

bool usb_responder_file_rename(
    usb_responder_file_ops_t* ops,
    const char* from_relative,
    const char* to_relative,
    const char* desire_storage) {
    char from_path[USB_RESPONDER_PATH_MAX_LEN];
    char to_path[USB_RESPONDER_PATH_MAX_LEN];
    usb_responder_storage_t from_storage = USB_RESPONDER_STORAGE_NAND;
    usb_responder_storage_t to_storage = USB_RESPONDER_STORAGE_NAND;
    if (!ops || !from_relative || !to_relative) {
        return false;
    }
    if (!build_path(from_relative, from_path, sizeof(from_path), &from_storage) ||
        !build_path(to_relative, to_path, sizeof(to_path), &to_storage) ||
        !path_storage_matches_desire(from_storage, desire_storage) ||
        !path_storage_matches_desire(to_storage, desire_storage) ||
        !ensure_storage_writeable(from_storage) ||
        (to_storage != from_storage && !ensure_storage_writeable(to_storage))) {
        return false;
    }
    if (path_is_storage_root(from_path) || path_is_storage_root(to_path)) {
        usb_responder_set_last_error("refusing to rename storage root");
        return false;
    }
    if (from_storage != to_storage) {
        usb_responder_set_last_error("cross-storage rename is not supported");
        return false;
    }
    pthread_mutex_lock(&ops->lock);
    bool ok = can_mutate_path(ops, from_path) && can_mutate_path(ops, to_path);
    if (ok && rename(from_path, to_path) != 0) {
        set_file_error("rename", to_path);
        ok = false;
    }
    pthread_mutex_unlock(&ops->lock);
    return ok;
}
