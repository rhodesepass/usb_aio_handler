/* usbaioctl <cmd...> —— usb_aio_handler 控制客户端 */
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define CTL_SOCK_PATH "/tmp/usb_aio_ctl.sock"

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s status|menu|greeter|select <func>|acquire <id>|release|display|none|resume\n", argv[0]);
        return 2;
    }

    char cmd[128] = "";
    for (int i = 1; i < argc; i++) {
        if (i > 1) strncat(cmd, " ", sizeof(cmd) - strlen(cmd) - 1);
        strncat(cmd, argv[i], sizeof(cmd) - strlen(cmd) - 1);
    }

    int fd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    if (fd < 0) { perror("socket"); return 1; }
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    strncpy(addr.sun_path, CTL_SOCK_PATH, sizeof(addr.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror(CTL_SOCK_PATH);
        return 1;
    }
    if (send(fd, cmd, strlen(cmd), 0) < 0) { perror("send"); return 1; }

    char reply[256];
    ssize_t r = recv(fd, reply, sizeof(reply) - 1, 0);
    if (r < 0) { perror("recv"); return 1; }
    reply[r] = '\0';
    printf("%s\n", reply);
    close(fd);
    return strncmp(reply, "OK", 2) == 0 ? 0 : 1;
}
