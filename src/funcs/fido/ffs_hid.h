#ifndef FIDO_FFS_HID_H
#define FIDO_FFS_HID_H

#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>

#define HID_REPORT_SIZE 64

/* 收到一个 64 字节 OUT report 时回调（在 USB 线程内同步调用） */
typedef void (*ffs_hid_report_cb)(const uint8_t report[HID_REPORT_SIZE], void *ctx);
/* 主机使能/失能（插拔/配置）状态变化回调 */
typedef void (*ffs_hid_state_cb)(bool connected, void *ctx);
/* 总线事件外送（usb_aio_handler 集成）：0=ENABLE 1=DISABLE 2=SUSPEND 3=RESUME */
typedef void (*ffs_hid_bus_cb)(int evt, void *ctx);

typedef struct ffs_hid {
    char mount[256];
    int ep0_fd;
    /* 数据端点 fd 由 ep0 线程 open/close，reader 线程与发送方读取，故标 volatile */
    volatile int ep_in_fd;
    volatile int ep_out_fd;
    volatile bool enabled;
    ffs_hid_report_cb on_report;
    void *report_ctx;
    ffs_hid_state_cb on_state;
    void *state_ctx;
    ffs_hid_bus_cb on_bus;
    void *bus_ctx;
    /* functionfs 数据端点文件无 .poll，必须用独立线程阻塞读 ep_out */
    pthread_t reader;
    volatile sig_atomic_t *stop;
} ffs_hid_t;

/* 打开 ep0 并写入 descriptor/strings。成功后等待主机使能。 */
bool ffs_hid_init(ffs_hid_t *h, const char *ffs_mount);
void ffs_hid_set_report_cb(ffs_hid_t *h, ffs_hid_report_cb cb, void *ctx);
void ffs_hid_set_state_cb(ffs_hid_t *h, ffs_hid_state_cb cb, void *ctx);
void ffs_hid_set_bus_cb(ffs_hid_t *h, ffs_hid_bus_cb cb, void *ctx);

/* 发送一个 64 字节 IN report（不足补 0，超出截断）。仅在 USB 线程调用。 */
bool ffs_hid_send_report(ffs_hid_t *h, const uint8_t *report, size_t len);

/* poll 主循环，直到 *stop 置位或致命错误。返回 true 表示正常退出。 */
bool ffs_hid_run(ffs_hid_t *h, volatile sig_atomic_t *stop);

void ffs_hid_close(ffs_hid_t *h);

#endif
