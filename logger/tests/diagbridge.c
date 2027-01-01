/* diagbridge.c: the other ends of the diagnostic connection, for test-diagbridge.sh.
   relay PROGRAM          tests the bridge, as the computer on the serial port and as the shell behind it
   connect COMMAND...     starts a shell on a socket and passes on what it reads and writes, until either of them ends
   answer SOCKET FILE...  answers one connection with each file, and prints what was asked */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

enum { PASTED = 140000 };

static int must(int result, const char *what)
{
    if (result < 0) { perror(what); exit(1); }
    return result;
}

static int ready(int fd, int milliseconds)
{
    struct pollfd wait = {.fd = fd, .events = POLLIN};
    return poll(&wait, 1, milliseconds) == 1;
}

static int listen_at(const char *path)
{
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    int server = must(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0), "socket");
    snprintf(address.sun_path, sizeof(address.sun_path), "%s", path);
    must(bind(server, (struct sockaddr *)&address, sizeof(address)), path);
    must(listen(server, 4), "listen");
    return server;
}

/* One bridge, its serial port and the socket where it asks for shells */
static int port, terminal, server;
static pid_t bridge;
static char seen[PASTED * 2];
static size_t seen_length;

static void begin(const char *program)
{
    char name[64];
    unlink("shell.sock");
    server = listen_at("shell.sock");
    must(openpty(&port, &terminal, name, NULL, NULL), "openpty");
    fcntl(port, F_SETFD, FD_CLOEXEC);
    fcntl(terminal, F_SETFD, FD_CLOEXEC);
    bridge = must(fork(), "fork");
    if (!bridge) {
        execl(program, program, "--device", name, "--socket", "shell.sock", (char *)NULL);
        _exit(127);
    }
    seen_length = 0;
}

static void hang_up(void)
{
    if (port >= 0) { close(port); close(terminal); }
    port = -1;
}

static void end(void)
{
    hang_up();
    close(server);
    kill(bridge, SIGTERM);
    waitpid(bridge, NULL, 0);
}

static int shell(void) { return ready(server, 10000) ? accept(server, NULL, NULL) : -1; }

/* Whether this text arrives at the port. What comes before it is skipped. */
static int shows(const char *text)
{
    size_t length = strlen(text);
    for (;;) {
        char *found = memmem(seen, seen_length, text, length);
        if (found) {
            size_t used = (size_t)(found - seen) + length;
            memmove(seen, seen + used, seen_length -= used);
            return 1;
        }
        if (seen_length == sizeof(seen) || !ready(port, 10000)) return 0;
        ssize_t count = read(port, seen + seen_length, sizeof(seen) - seen_length);
        if (count <= 0) return 0;
        seen_length += (size_t)count;
    }
}

static int receives(int connection, const char *bytes, size_t length)
{
    char buffer[64];
    size_t have = 0;
    while (have < length && ready(connection, 10000)) {
        ssize_t count = read(connection, buffer + have, sizeof(buffer) - have);
        if (count <= 0) break;
        have += (size_t)count;
    }
    return have == length && !memcmp(buffer, bytes, length);
}

static int sends(int fd, const char *bytes, size_t length) { return write(fd, bytes, length) == (ssize_t)length; }

/* Sends a lot of text through the bridge in small pieces while the other end reads it. */
static int passes(int from, int to, size_t piece)
{
    static char pasted[PASTED + 1], arrived[PASTED];
    size_t sent = 0, got = 0;
    time_t deadline = time(NULL) + 30;
    for (int i = 0; i < PASTED / 7; ++i) sprintf(pasted + 7 * i, "%06d;", i);
    fcntl(from, F_SETFL, O_NONBLOCK);
    while (got < PASTED && time(NULL) < deadline) {
        struct pollfd wait[2] = {{.fd = to, .events = POLLIN}, {.fd = sent < PASTED ? from : -1, .events = POLLOUT}};
        ssize_t count;
        if (poll(wait, 2, 1000) < 0) return 0;
        if (wait[1].revents & POLLOUT) {
            count = write(from, pasted + sent, PASTED - sent < piece ? PASTED - sent : piece);
            if (count < 0 && errno != EAGAIN) return 0;
            if (count > 0) sent += (size_t)count;
        }
        if (wait[0].revents) {
            count = read(to, arrived + got, PASTED - got);
            if (count <= 0) return 0;
            got += (size_t)count;
        }
    }
    return got == PASTED && !memcmp(arrived, pasted, PASTED);
}

static int failures;
static void check(int okay, const char *name)
{
    printf("%s %s\n", okay ? "PASS" : "FAIL", name);
    failures += !okay;
}

static int relay(const char *program)
{
    static const char telnet[] = "\xff\xfb\x01ls\r\n\xff\xfa\x1f\x00\x50\x00\x18\xff\xf0pwd\r\x00x\x03\t";
    int first, second;
    char byte;

    begin(program);
    first = shell();
    check(first >= 0, "a connection asks for a shell by itself");
    check(sends(first, "openwave:/tmp$ ", 15) && shows("openwave:/tmp$ "), "its prompt arrives");
    check(sends(port, telnet, sizeof(telnet) - 1) && receives(first, "ls\rpwd\rx\x03\t", 10), "telnet's own bytes don't reach the shell");
    check(sends(first, "a\xff" "b\r\n", 5) && shows("a\xff\xff" "b\r\n"), "other bytes reach the computer");
    hang_up();
    check(ready(first, 10000) && read(first, &byte, 1) == 0, "hanging up ends the shell");
    close(first);
    end();

    begin(program);
    first = shell();
    usleep(1200000);
    close(first);
    second = shell();
    check(second >= 0 && sends(second, "fresh$ ", 7) && shows("fresh$ "), "a new shell follows one that exits");
    close(second);
    end();

    begin(program);
    close(shell());
    check(shows("press Enter to try again"), "after a shell that ends at once comes a question");
    check(!ready(server, 1000), "and no new one by itself");
    first = sends(port, "abc\r\n", 5) ? shell() : -1;
    check(first >= 0 && sends(port, "id\r", 3) && receives(first, "id\r", 3), "but with Enter");
    close(first);
    end();

    begin(program);
    first = shell();
    check(passes(port, first, 1024), "a large paste arrives whole");
    check(passes(first, port, 4096), "and so does a lot of output");
    close(first);
    end();
    return failures != 0;
}

/* Writes everything, also if the other side is slow. */
static int pass_on(int from, int to)
{
    char buffer[65536];
    ssize_t count = read(from, buffer, sizeof(buffer));
    for (ssize_t done = 0, now; done < count; done += now)
        if ((now = write(to, buffer + done, (size_t)(count - done))) < 0) return 0;
    return count > 0;
}

static int connect_to(char **command)
{
    int pair[2], status;
    signal(SIGPIPE, SIG_IGN);
    must(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair), "socketpair");
    pid_t child = must(fork(), "fork");
    if (!child) {
        signal(SIGPIPE, SIG_DFL);
        signal(SIGINT, SIG_DFL); /* A script starts its helpers with both of these ignored. */
        signal(SIGQUIT, SIG_DFL);
        dup2(pair[1], 0);
        dup2(pair[1], 1);
        execvp(command[0], command);
        _exit(127);
    }
    close(pair[1]);
    for (;;) {
        struct pollfd wait[2] = {{.fd = 0, .events = POLLIN}, {.fd = pair[0], .events = POLLIN}};
        if (poll(wait, 2, -1) < 0) break;
        if (wait[1].revents && !pass_on(pair[0], 1)) break;
        if (wait[0].revents && !pass_on(0, pair[0])) break;
    }
    close(pair[0]);
    alarm(10);
    waitpid(child, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

static int answer(const char *path, char **files)
{
    int source = listen_at(path);
    puts("ready");
    fflush(stdout);
    for (; *files; ++files) {
        char question[200];
        int connection = must(accept(source, NULL, NULL), "accept"), file = must(open(*files, O_RDONLY), *files);
        ssize_t count = read(connection, question, sizeof(question));
        if (count > 0) must((int)write(1, question, (size_t)count), "write");
        while (pass_on(file, connection)) continue;
        close(connection);
        close(file);
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "relay")) return relay(argv[2]);
    if (argc > 2 && !strcmp(argv[1], "connect")) return connect_to(argv + 2);
    if (argc > 3 && !strcmp(argv[1], "answer")) return answer(argv[2], argv + 3);
    fprintf(stderr, "Usage: diagbridge relay PROGRAM | connect COMMAND... | answer SOCKET FILE...\n");
    return 2;
}
