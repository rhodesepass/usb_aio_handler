#pragma once
#include <pthread.h>
#include <stddef.h>

/* musl 默认线程栈 128KB，全部线程必须走这里压栈（内存预算见计划） */
#define AIO_STACK_DEFAULT (32 * 1024)
#define AIO_STACK_CRYPTO  (48 * 1024)

int aio_thread_create(pthread_t *t, void *(*fn)(void *), void *arg, size_t stack);
