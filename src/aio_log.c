#include "aio_log.h"
#include <stdarg.h>
#include <stdio.h>
#include <time.h>

aio_log_level_t g_aio_log_level = AIO_LOG_INFO;

void aio_log(aio_log_level_t lv, const char *fmt, ...) {
    if (lv > g_aio_log_level) return;
    static const char tag[] = {'E', 'I', 'D'};
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    fprintf(stderr, "[%6ld.%03ld %c] ", ts.tv_sec, ts.tv_nsec / 1000000, tag[lv]);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}
