#include "aio_util.h"
#include <limits.h>
#include <stdio.h>
#include <string.h>

int aio_thread_create(pthread_t *t, void *(*fn)(void *), void *arg, size_t stack) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    if (stack < (size_t)PTHREAD_STACK_MIN) stack = PTHREAD_STACK_MIN;
    pthread_attr_setstacksize(&attr, stack);
    int r = pthread_create(t, &attr, fn, arg);
    pthread_attr_destroy(&attr);
    return r;
}

bool aio_sd_mounted(void) {
    FILE *f = fopen("/proc/self/mountinfo", "r");
    if (!f) {
        return false;
    }

    char line[2048];
    bool mounted = false;
    while (fgets(line, sizeof(line), f)) {
        char mount_point[256];
        char fs_type[64];
        char mount_source[256];
        char *sep = strstr(line, " - ");

        if (sscanf(line, "%*s %*s %*s %*s %255s", mount_point) != 1) {
            continue;
        }
        if (!sep || strcmp(mount_point, "/sd") != 0) {
            continue;
        }
        if (sscanf(sep + 3, "%63s %255s", fs_type, mount_source) != 2) {
            continue;
        }
        /* NAND 启动时是 mmcblk0p1，SD 启动时是 mmcblk0p3，只认 mmc 块设备 */
        if (strstr(mount_source, "/dev/mmcblk") != NULL) {
            mounted = true;
            break;
        }
    }
    fclose(f);
    return mounted;
}
