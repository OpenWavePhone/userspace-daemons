#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define HALF_SOCKET "/var/half.sock" /* bound here by diagshell@.service */

static int usage(FILE *stream)
{
    fprintf(stream,
            "Usage: halfctl COMMAND\n"
            "  status               service summary\n"
            "  backends             installed hardware backends\n"
            "  devices              devices reported by the backends\n"
            "  capabilities         state of every hardware subsystem\n"
            "  inspect SUBSYSTEM    details for modem, audio, display or another subsystem\n"
            "  diagnostics          backend failures, denials and warnings\n"
            "  version              client and service versions\n"
            "This shell can only look. It cannot call, change settings or read a device's data.\n");
    return stream == stdout ? 0 : 2;
}

static int unreachable(void)
{
    fprintf(stderr, "halfctl: HALF does not answer. It may not be installed or not be running.\n");
    return 1;
}

static int show(int fd)
{
    char buffer[1024];
    int ended = 0, code = -1;
    for (;;) {
        ssize_t count = read(fd, buffer, sizeof buffer);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        for (ssize_t i = 0; i < count; ++i) {
            unsigned char byte = (unsigned char)buffer[i];
            if (ended) code = byte;
            else if (!byte) ended = 1;
            else putchar((byte < ' ' && byte != '\n') || byte == 0x7f ? '?' : byte);
        }
    }
    fflush(stdout);
    if (code < 0) fprintf(stderr, "halfctl: the answer is not complete, try again\n");
    return code < 0 ? 1 : code;
}

int main(int argc, char **argv)
{
    if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "help"))) return usage(stdout);
    if (argc < 2 || argc > 3) return usage(stderr);
    char request[64];
    int size = snprintf(request, sizeof request, "%s%s%s\n", argv[1], argc == 3 ? " " : "", argc == 3 ? argv[2] : "");
    if (size >= (int)sizeof request || strchr(request, '\n') != request + size - 1) return usage(stderr);
    struct sockaddr_un address = {.sun_family = AF_UNIX, .sun_path = HALF_SOCKET};
    signal(SIGPIPE, SIG_IGN);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || connect(fd, (struct sockaddr *)&address, sizeof address) || write(fd, request, (size_t)size) != size)
        return unreachable();
    return show(fd);
}
