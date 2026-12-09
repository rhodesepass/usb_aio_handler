#pragma once
#include <stdint.h>

typedef struct {
    uint32_t suspend_timeout_ms; /* 总线失联判为拔线的等待时间 */
} manager_cfg_t;

/* 阻塞运行直到 manager_request_stop()。返回非 0 = 初始化失败 */
int manager_run(const manager_cfg_t *cfg);
/* 信号处理器可调 */
void manager_request_stop(void);
