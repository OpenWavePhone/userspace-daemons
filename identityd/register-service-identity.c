#define _GNU_SOURCE
#include "identity.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    int invalidate = argc == 3 && !strcmp(argv[1], "--invalidate");
    if ((!invalidate && argc != 2) || (invalidate && argc != 3)) {
        fprintf(stderr, "usage: %s [--invalidate] SERVICE\n", argv[0]);
        return 2;
    }
    const char *name = argv[invalidate ? 2 : 1];
    if (!identity_find(name)) {
        fprintf(stderr, "unknown supervised service\n");
        return 2;
    }
    char request[128];
    if (invalidate) {
        snprintf(request, sizeof(request), "INVALIDATE %s\n", name);
    } else {
        const char *main_pid = getenv("MAINPID");
        if (!main_pid || !*main_pid) {
            fprintf(stderr, "MAINPID is not set; run this from ExecStartPost\n");
            return 2;
        }
        snprintf(request, sizeof(request), "REGISTER %s %s\n", name, main_pid);
    }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) { perror("socket"); return 1; }
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    snprintf(address.sun_path, sizeof(address.sun_path), "%s", OPENWAVE_SOCKET_PATH);
    if (connect(fd, (struct sockaddr *)&address, sizeof(address))) { perror("connect to the identity registrar"); return 1; }
    if (send(fd, request, strlen(request), MSG_NOSIGNAL) < 0) { perror("send"); return 1; }
    char reply[16] = {0};
    ssize_t count = recv(fd, reply, sizeof(reply) - 1, 0);
    close(fd);
    if (count <= 0 || strcmp(reply, "OK\n")) {
        fprintf(stderr, "the identity registrar refused %s of %s\n", invalidate ? "invalidation" : "registration", name);
        return 1;
    }
    return 0;
}
