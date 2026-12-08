#pragma once
#include "fido_ui.h"
#include <signal.h>

/* 返回走 drm_app_neo IPC 的 fido_ui_t 实现。stop 用于拔线/切换时提前放弃等待。 */
const fido_ui_t *fido_ui_ipc_interface(volatile sig_atomic_t *stop);
