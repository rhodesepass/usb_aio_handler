#include "aio_log.h"
#include "manager.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void on_signal(int sig) {
    (void)sig;
    manager_request_stop();
}

int main(int argc, char **argv) {
    manager_cfg_t cfg = { .suspend_timeout_ms = 2000 };

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-v") == 0) {
            g_aio_log_level = AIO_LOG_DEBUG;
        } else if (strcmp(argv[i], "--suspend-timeout") == 0 && i + 1 < argc) {
            cfg.suspend_timeout_ms = (uint32_t)atoi(argv[++i]);
        } else {
            fprintf(stderr, "usage: %s [-v] [--suspend-timeout <ms>]\n", argv[0]);
            return 2;
        }
    }

    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa = { 0 };
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    /* 内存预算：限制 stdio 缓冲 */
    setvbuf(stderr, NULL, _IOLBF, 512);

    log_info("usb_aio_handler starting (suspend_timeout=%ums)", cfg.suspend_timeout_ms);
    return manager_run(&cfg);
}
