#pragma once
#include <stddef.h>

#ifndef CTL_SOCK_PATH
#define CTL_SOCK_PATH "/tmp/usb_aio_ctl.sock"
#endif

/* 与插件客户端约定的独占锁和模式名上限（含结尾 NUL）。 */
#ifndef USB_PLUGIN_LOCK
#define USB_PLUGIN_LOCK "/run/epass-usb-plugin.lock"
#endif
#define USB_PLUGIN_ID_SIZE 32

/* 返回监听 fd，失败 -1 */
int ctl_sock_open(void);
void ctl_sock_close(int lfd);

/* handler 把 cmd 的处理结果写进 reply（"OK ..."/"ERR ..."） */
typedef void (*ctl_cmd_handler_t)(int cfd, const char *cmd, char *reply, size_t cap);

/* 监听 fd 可读时调用：accept 一个连接、收一包、回一包、关闭 */
void ctl_sock_process(int lfd, ctl_cmd_handler_t handler);
