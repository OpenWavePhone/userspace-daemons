#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define PORT_NAME "org.openwave.diagnostics"
#define SHELL_SOCKET "/run/openwave/diagshell.sock"
#define CAPACITY 16384
#define RESCAN_MS 5000
#define IDLE_MS 500
#define RESPAWN_MS 1000

typedef struct {
    unsigned char data[CAPACITY];
    size_t length;
} Buffer;

typedef struct {
    const char *device;
    const char *sysfs;
    const char *port_name;
    const char *socket_path;
    int port;
    int shell;
    int connected;
    int held;
    int waiting_reported;
    int telnet;
    int after_cr;
    int64_t started;
    Buffer input;
    Buffer output;
} Bridge;

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static size_t room(const Buffer *buffer)
{
    return CAPACITY - buffer->length;
}

static void append(Buffer *buffer, unsigned char c)
{
    if (room(buffer)) buffer->data[buffer->length++] = c;
}

static void say(Bridge *b, const char *text)
{
    while (*text) append(&b->output, (unsigned char)*text++);
}

static int drain(int fd, Buffer *buffer)
{
    while (buffer->length) {
        ssize_t written = write(fd, buffer->data, buffer->length);
        if (written < 0) return errno == EAGAIN || errno == EINTR ? 0 : -1;
        if (!written) return 0;
        buffer->length -= (size_t)written;
        memmove(buffer->data, buffer->data + written, buffer->length);
    }
    return 0;
}

static void close_shell(Bridge *b)
{
    if (b->shell >= 0) close(b->shell);
    b->shell = -1;
    b->input.length = 0;
}

static void hold(Bridge *b, const char *text)
{
    close_shell(b);
    b->held = 1;
    say(b, text);
}

static void start_shell(Bridge *b)
{
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    close_shell(b);
    b->held = 0;
    b->after_cr = 0;
    if (snprintf(address.sun_path, sizeof address.sun_path, "%s", b->socket_path) >= (int)sizeof address.sun_path) {
        hold(b, "\r\ndiagbridge: the shell socket path is too long\r\n");
        return;
    }
    b->shell = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (b->shell < 0 || connect(b->shell, (struct sockaddr *)&address, sizeof address)) {
        fprintf(stderr, "diagbridge: cannot start the shell: %s\n", strerror(errno));
        hold(b, "\r\ndiagbridge: cannot start the shell; press Enter to try again\r\n");
        return;
    }
    b->started = now_ms();
}

static void shell_ended(Bridge *b)
{
    if (now_ms() - b->started < RESPAWN_MS) hold(b, "\r\ndiagbridge: the shell ended at once; press Enter to try again\r\n");
    else {
        say(b, "\r\n");
        start_shell(b);
    }
}

static void key(Bridge *b, unsigned char c)
{
    if (b->after_cr) {
        b->after_cr = 0;
        if (c == '\n' || c == 0) return;
    }
    if (b->held) {
        if (c == '\r' || c == '\n') {
            start_shell(b);
            b->after_cr = c == '\r';
        }
        return;
    }
    if (c == '\r') b->after_cr = 1;
    if (b->shell >= 0) append(&b->input, c);
}

static void receive(Bridge *b, const unsigned char *data, size_t size)
{
    for (size_t i = 0; i < size; ++i) {
        unsigned char c = data[i];
        switch (b->telnet) {
        case 0:
            if (c == 255) b->telnet = 1;
            else key(b, c);
            break;
        case 1:
            if (c == 255) key(b, c);
            b->telnet = c >= 251 && c <= 254 ? 2 : c == 250 ? 3 : 0;
            break;
        case 2: b->telnet = 0; break;
        case 3:
            if (c == 255) b->telnet = 4;
            break;
        case 4: b->telnet = c == 240 ? 0 : 3; break;
        }
    }
}

static int find_port(Bridge *b, char *path, size_t size)
{
    if (b->device) {
        snprintf(path, size, "%s", b->device);
        return 1;
    }
    DIR *directory = opendir(b->sysfs);
    if (!directory) return 0;
    struct dirent *entry;
    int found = 0;
    while (!found && (entry = readdir(directory))) {
        if (strncmp(entry->d_name, "vport", 5)) continue;
        char name_path[512], name[128] = "";
        snprintf(name_path, sizeof name_path, "%s/%s/name", b->sysfs, entry->d_name);
        FILE *file = fopen(name_path, "re");
        if (!file) continue;
        if (fgets(name, sizeof name, file)) name[strcspn(name, "\n")] = 0;
        fclose(file);
        if (!strcmp(name, b->port_name)) {
            snprintf(path, size, "/dev/%s", entry->d_name);
            found = 1;
        }
    }
    closedir(directory);
    return found;
}

static void open_port(Bridge *b)
{
    char path[512];
    if (!find_port(b, path, sizeof path)) {
        if (!b->waiting_reported) fprintf(stderr, "diagbridge: waiting for the %s port\n", b->port_name);
        b->waiting_reported = 1;
        return;
    }
    b->port = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
    if (b->port < 0) {
        if (!b->waiting_reported) fprintf(stderr, "diagbridge: cannot open %s: %s\n", path, strerror(errno));
        b->waiting_reported = 1;
        return;
    }
    b->waiting_reported = 0;
    if (b->device && isatty(b->port)) {
        struct termios mode;
        if (!tcgetattr(b->port, &mode)) {
            cfmakeraw(&mode);
            tcsetattr(b->port, TCSANOW, &mode);
        }
    }
    fprintf(stderr, "diagbridge: listening on %s\n", path);
}

static void disconnect(Bridge *b)
{
    close_shell(b);
    b->output.length = 0;
    b->held = 0;
    b->telnet = 0;
    b->after_cr = 0;
    if (b->connected) fprintf(stderr, "diagbridge: client disconnected\n");
    b->connected = 0;
}

static void close_port(Bridge *b)
{
    disconnect(b);
    if (b->port >= 0) close(b->port);
    b->port = -1;
}

static void from_shell(Bridge *b)
{
    unsigned char data[2048];
    size_t wanted = room(&b->output) / 2;
    if (wanted > sizeof data) wanted = sizeof data;
    if (!wanted) return;
    ssize_t got = read(b->shell, data, wanted);
    if (got < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if (got <= 0) {
        shell_ended(b);
        return;
    }
    for (ssize_t i = 0; i < got; ++i) {
        append(&b->output, data[i]);
        if (data[i] == 255) append(&b->output, data[i]);
    }
}

static void usage(FILE *stream)
{
    fprintf(stream, "Usage: diagbridge [--port-name NAME] [--device PATH] [--sysfs DIR] [--socket PATH]\n");
}

int main(int argc, char **argv)
{
    static Bridge b = {.sysfs = "/sys/class/virtio-ports", .port_name = PORT_NAME, .socket_path = SHELL_SOCKET,
                       .port = -1, .shell = -1};
    static const struct option options[] = {
        {"port-name", required_argument, 0, 'p'}, {"device", required_argument, 0, 'D'},
        {"sysfs", required_argument, 0, 's'}, {"socket", required_argument, 0, 'S'},
        {"help", no_argument, 0, 'h'}, {0, 0, 0, 0},
    };
    int option;
    while ((option = getopt_long(argc, argv, "h", options, NULL)) != -1) {
        switch (option) {
        case 'p': b.port_name = optarg; break;
        case 'D': b.device = optarg; break;
        case 's': b.sysfs = optarg; break;
        case 'S': b.socket_path = optarg; break;
        case 'h': usage(stdout); return 0;
        default: usage(stderr); return 2;
        }
    }
    if (optind != argc) {
        usage(stderr);
        return 2;
    }
    if (geteuid() == 0 || getegid() == 0) {
        fprintf(stderr, "diagbridge: refusing to run as root\n");
        return 1;
    }
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGHUP);
    sigprocmask(SIG_BLOCK, &mask, NULL);
    signal(SIGPIPE, SIG_IGN);
    int signals = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
    if (signals < 0) {
        perror("diagbridge: signalfd");
        return 1;
    }
    for (;;) {
        if (b.port < 0) open_port(&b);
        struct pollfd fds[3] = {{.fd = signals, .events = POLLIN}, {.fd = b.port}, {.fd = b.shell}};
        if (room(&b.input)) fds[1].events |= POLLIN;
        if (b.output.length) fds[1].events |= POLLOUT;
        if (room(&b.output) >= 2) fds[2].events |= POLLIN;
        else fds[2].fd = -1;
        if (b.input.length) {
            fds[2].fd = b.shell;
            fds[2].events |= POLLOUT;
        }
        int timeout = b.port < 0 ? RESCAN_MS : b.connected ? -1 : IDLE_MS;
        if (poll(fds, 3, timeout) < 0) {
            if (errno == EINTR) continue;
            perror("diagbridge: poll");
            break;
        }
        if (fds[0].revents & POLLIN) break;
        if (b.port < 0) continue;
        if (fds[1].revents & (POLLERR | POLLNVAL)) {
            close_port(&b);
            continue;
        }
        if (fds[1].revents & POLLHUP) {
            if (b.device) close_port(&b);
            else disconnect(&b);
            poll(fds, 1, IDLE_MS);
            if (fds[0].revents & POLLIN) break;
            continue;
        }
        if (!b.connected) {
            b.connected = 1;
            fprintf(stderr, "diagbridge: client connected\n");
            start_shell(&b);
        }
        if (fds[1].revents & POLLIN) {
            unsigned char data[512];
            size_t wanted = room(&b.input) < sizeof data ? room(&b.input) : sizeof data;
            ssize_t got = read(b.port, data, wanted);
            if (got > 0) receive(&b, data, (size_t)got);
            else if (got == 0 || (errno != EAGAIN && errno != EINTR)) {
                if (got < 0 && (errno == EIO || errno == ENODEV || errno == ENXIO)) close_port(&b);
                else disconnect(&b);
                poll(fds, 1, IDLE_MS);
                if (fds[0].revents & POLLIN) break;
                continue;
            }
        }
        if (b.shell >= 0 && b.shell == fds[2].fd && (fds[2].revents & (POLLIN | POLLHUP | POLLERR))) from_shell(&b);
        if (b.shell >= 0 && drain(b.shell, &b.input)) shell_ended(&b);
        if (b.port >= 0 && drain(b.port, &b.output)) close_port(&b);
    }
    close_port(&b);
    return 0;
}
