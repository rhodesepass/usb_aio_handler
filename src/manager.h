#pragma once
#include <stdint.h>

typedef struct {
    uint32_t suspend_timeout_ms; /* SUSPEND 持续视为拔线的阈值，默认 7000 */
} manager_cfg_t;

/* 阻塞运行直到 manager_request_stop()。返回非 0 = 初始化失败 */
int manager_run(const manager_cfg_t *cfg);
/* 信号处理器可调 */
void manager_request_stop(void);
