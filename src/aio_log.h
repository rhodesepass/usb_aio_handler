#pragma once

typedef enum { AIO_LOG_ERROR = 0, AIO_LOG_INFO, AIO_LOG_DEBUG } aio_log_level_t;

extern aio_log_level_t g_aio_log_level;

void aio_log(aio_log_level_t lv, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

#define log_error(...) aio_log(AIO_LOG_ERROR, __VA_ARGS__)
#define log_info(...)  aio_log(AIO_LOG_INFO, __VA_ARGS__)
#define log_debug(...) aio_log(AIO_LOG_DEBUG, __VA_ARGS__)
