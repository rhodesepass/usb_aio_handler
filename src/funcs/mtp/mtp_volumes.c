// SPDX-License-Identifier: GPL-3.0-or-later
#include "buildconf.h"
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "mtp.h"

#ifndef MTP_SD_ROOT
#define MTP_SD_ROOT "/sd"
#endif
#ifndef MTP_CONF_DIR
#define MTP_CONF_DIR "/etc/umtprd"
#endif
#ifndef MTP_MOUNTINFO
#define MTP_MOUNTINFO "/proc/self/mountinfo"
#endif
#ifndef STATX_MNT_ID_UNIQUE
#define STATX_MNT_ID_UNIQUE 0x4000U
#endif

static int card_path(const char *path)
{
    size_t n = strlen(MTP_SD_ROOT);
    return !strncmp(path, MTP_SD_ROOT, n) && (!path[n] || path[n] == '/');
}

/* Keep the original directory open for the full MTP session. A lazy
 * unmount must never redirect an in-flight operation into the lower tree. */
static int same_card(mtp_ctx *ctx)
{
    struct statx now;
    return ctx->sd_fd >= 0 &&
        !statx(AT_FDCWD, MTP_SD_ROOT, AT_SYMLINK_NOFOLLOW, STATX_MNT_ID_UNIQUE | STATX_INO, &now) &&
        (now.stx_mask & STATX_MNT_ID_UNIQUE) && now.stx_mnt_id == ctx->sd_mount &&
        now.stx_ino == ctx->sd_inode;
}

static void select_card(mtp_ctx *ctx)
{
    int fd = open(MTP_SD_ROOT, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return;
    struct statx mount, unique;
    if (statx(fd, "", AT_EMPTY_PATH, STATX_MNT_ID, &mount) ||
        !(mount.stx_mask & STATX_MNT_ID) ||
        statx(fd, "", AT_EMPTY_PATH, STATX_MNT_ID_UNIQUE | STATX_INO, &unique) ||
        !(unique.stx_mask & STATX_MNT_ID_UNIQUE)) goto fail;
    FILE *f = fopen(MTP_MOUNTINFO, "r");
    if (!f) goto fail;
    char line[2048], point[256];
    uint64_t id;
    int valid = 0;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%" SCNu64 " %*s %*s %*s %255s", &id, point) == 2 &&
            id == mount.stx_mnt_id && !strcmp(point, MTP_SD_ROOT) &&
            (strstr(line, " - vfat /dev/mmcblk0p1 ") ||
             strstr(line, " - vfat /dev/mmcblk0p4 "))) {
            valid = 1;
            break;
        }
    }
    fclose(f);
    if (valid) {
        ctx->sd_fd = fd;
        ctx->sd_mount = unique.stx_mnt_id;
        ctx->sd_inode = unique.stx_ino;
        return;
    }
fail:
    close(fd);
}

int mtp_load_volumes(mtp_ctx *ctx)
{
    select_card(ctx);
    const char *conf = ctx->sd_fd >= 0 ? MTP_CONF_DIR "/umtprd_sd.conf" :
                                         MTP_CONF_DIR "/umtprd_nosd.conf";
    if (mtp_load_config_file(ctx, conf) || !ctx->storages[0].root_path) return -1;
    if (ctx->sd_fd < 0) return 0;
    if (!same_card(ctx)) return -1;
    for (int i = 0; i < MAX_STORAGE_NB && ctx->storages[i].root_path; ++i)
        if (!strcmp(ctx->storages[i].root_path, MTP_SD_ROOT)) return 0;
    return -1;
}

int mtp_storage_available(mtp_ctx *ctx, const char *path)
{
    return !card_path(path) || same_card(ctx);
}

/* Called after the responder's canonicalization and name checks. Also
 * covers /sd when reached through the system storage tree. */
char *mtp_pin_path(mtp_ctx *ctx, char *path)
{
    if (!path || !card_path(path)) return path;
    char *pinned = NULL;
    if (same_card(ctx) &&
        asprintf(&pinned, "/proc/self/fd/%d%s", ctx->sd_fd, path + strlen(MTP_SD_ROOT)) < 0)
        pinned = NULL;
    free(path);
    return pinned;
}
