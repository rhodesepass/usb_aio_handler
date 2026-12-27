#include "usb_plugin.h"
#include "ctl_sock.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

void usb_plugin_release(usb_plugin_t *plugin, bool failed) {
    if (plugin->ctl_fd >= 0) {
        if (failed) send(plugin->ctl_fd, "failed", 6, MSG_NOSIGNAL | MSG_DONTWAIT);
        close(plugin->ctl_fd);
        plugin->ctl_fd = -1;
    }
    if (plugin->lock_fd >= 0) {
        close(plugin->lock_fd);
        plugin->lock_fd = -1;
    }
}

int usb_plugin_acquire(usb_plugin_t *plugin, const char *id) {
    *plugin = (usb_plugin_t){ .lock_fd = -1, .ctl_fd = -1 };
    char cmd[sizeof("acquire ") + USB_PLUGIN_ID_SIZE];
    if (!id || !*id || strlen(id) >= USB_PLUGIN_ID_SIZE) {
        errno = EINVAL;
        return -1;
    }
    plugin->lock_fd = open(USB_PLUGIN_LOCK, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (plugin->lock_fd < 0 || flock(plugin->lock_fd, LOCK_EX | LOCK_NB)) goto fail;
    plugin->ctl_fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    int fd = plugin->ctl_fd;
    struct sockaddr_un addr = { .sun_family = AF_UNIX, .sun_path = CTL_SOCK_PATH };
    if (fd < 0 || connect(fd, (struct sockaddr *)&addr, sizeof(addr))) goto fail;
    int len = snprintf(cmd, sizeof(cmd), "acquire %s", id);
    if (send(fd, cmd, len, MSG_NOSIGNAL) != len) goto fail;
    struct pollfd p = { .fd = fd, .events = POLLIN };
    int rc = poll(&p, 1, 10000);
    if (rc <= 0) {
        if (!rc) errno = ETIMEDOUT;
        goto fail;
    }
    char reply[64];
    if (recv(fd, reply, sizeof(reply), 0) != 2 || memcmp(reply, "OK", 2)) {
        errno = EBUSY;
        goto fail;
    }
    return 0;

fail: {
        int err = errno;
        usb_plugin_release(plugin, false);
        errno = err;
        return -1;
    }
}

bool usb_plugin_stop_requested(const usb_plugin_t *plugin) {
    char msg[16];
    ssize_t n = recv(plugin->ctl_fd, msg, sizeof(msg), MSG_DONTWAIT);
    if (n < 0) return errno != EAGAIN && errno != EINTR;
    return n == 0 || (n == 4 && !memcmp(msg, "stop", 4));
}
