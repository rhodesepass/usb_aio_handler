#include "ctl_sock.h"
#include "aio_log.h"

#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

int ctl_sock_open(void) {
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    unlink(CTL_SOCK_PATH);
    strncpy(addr.sun_path, CTL_SOCK_PATH, sizeof(addr.sun_path) - 1);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(fd, 4) < 0) {
        log_error("ctl: bind/listen %s: %s", CTL_SOCK_PATH, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

void ctl_sock_close(int lfd) {
    if (lfd >= 0) close(lfd);
    unlink(CTL_SOCK_PATH);
}

void ctl_sock_process(int lfd, ctl_cmd_handler_t handler) {
    int cfd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
    if (cfd < 0) return;
    /* 客户端不发包也不能卡住 manager 主循环 */
    struct timeval tv = { .tv_sec = 0, .tv_usec = 500 * 1000 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    char cmd[128], reply[256];
    ssize_t r = recv(cfd, cmd, sizeof(cmd) - 1, MSG_TRUNC);
    if (r > 0 && (size_t)r < sizeof(cmd) && !memchr(cmd, '\0', r)) {
        cmd[r] = '\0';
        /* 去尾部换行，容忍 echo | nc 式调用 */
        while (r > 0 && (cmd[r - 1] == '\n' || cmd[r - 1] == '\r')) cmd[--r] = '\0';
        reply[0] = '\0';
        handler(cfd, cmd, reply, sizeof(reply));
        send(cfd, reply, strlen(reply), MSG_NOSIGNAL);
    }
    close(cfd);
}
