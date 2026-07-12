#pragma once
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>

/* musl 默认线程栈 128KB，全部线程必须走这里压栈（内存预算见计划） */
#define AIO_STACK_DEFAULT (32 * 1024)
#define AIO_STACK_CRYPTO  (48 * 1024)

int aio_thread_create(pthread_t *t, void *(*fn)(void *), void *arg, size_t stack);

/* /sd 是否当前挂在某个 mmcblk 分区上。扫 /proc/self/mountinfo 现算，
 * 不看 /tmp/sd_mounted 标志文件（那玩意会跟真实挂载状态脱节）。 */
bool aio_sd_mounted(void);
