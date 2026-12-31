#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/landlock.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define SHELL "/bin/busybox"
#define RUN (LANDLOCK_ACCESS_FS_EXECUTE | LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR)
#define READ (LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR)
#define DEVICE (LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR | LANDLOCK_ACCESS_FS_WRITE_FILE \
    | LANDLOCK_ACCESS_FS_TRUNCATE | LANDLOCK_ACCESS_FS_IOCTL_DEV)
#define SCRATCH (READ | LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_TRUNCATE | LANDLOCK_ACCESS_FS_REMOVE_DIR \
    | LANDLOCK_ACCESS_FS_REMOVE_FILE | LANDLOCK_ACCESS_FS_MAKE_DIR | LANDLOCK_ACCESS_FS_MAKE_REG \
    | LANDLOCK_ACCESS_FS_MAKE_SOCK | LANDLOCK_ACCESS_FS_MAKE_FIFO | LANDLOCK_ACCESS_FS_MAKE_SYM \
    | LANDLOCK_ACCESS_FS_REFER)

static const struct {
    const char *path;
    __u64 access;
} rules[] = {
    {SHELL, RUN},
    {"/lib64", RUN},
#if defined(__aarch64__)
    {"/lib/ld-linux-aarch64.so.1", LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_EXECUTE},
#endif
    {"/bin", READ},
    {"/etc", READ},
    {"/bin/loggerctl", RUN},
    {"/bin/halfctl", RUN},
    {"/var/log/openwave", READ},
    {"/tmp", SCRATCH},
    {"/dev", LANDLOCK_ACCESS_FS_READ_DIR},
    {"/dev/null", DEVICE},
    {"/dev/zero", DEVICE},
    {"/dev/urandom", DEVICE},
    {"/dev/tty", DEVICE},
    {"/dev/pts", DEVICE},
};

static int allow(int ruleset, const char *path, __u64 access)
{
    int fd = open(path, O_PATH | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? 0 : -1;
    struct landlock_path_beneath_attr rule = {.allowed_access = access, .parent_fd = fd};
    int result = (int)syscall(SYS_landlock_add_rule, ruleset, LANDLOCK_RULE_PATH_BENEATH, &rule, 0);
    if (result && errno == EINVAL) {
        rule.allowed_access &= LANDLOCK_ACCESS_FS_EXECUTE | LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_WRITE_FILE
            | LANDLOCK_ACCESS_FS_TRUNCATE | LANDLOCK_ACCESS_FS_IOCTL_DEV;
        result = (int)syscall(SYS_landlock_add_rule, ruleset, LANDLOCK_RULE_PATH_BENEATH, &rule, 0);
    }
    close(fd);
    return result;
}

static int restrict_self(void)
{
    if (syscall(SYS_landlock_create_ruleset, NULL, 0, LANDLOCK_CREATE_RULESET_VERSION) < 6) {
        errno = EOPNOTSUPP;
        return -1;
    }
    struct landlock_ruleset_attr policy = {.handled_access_fs = (1ULL << 16) - 1,
        .scoped = LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET | LANDLOCK_SCOPE_SIGNAL};
    int ruleset = (int)syscall(SYS_landlock_create_ruleset, &policy, sizeof policy, 0);
    if (ruleset < 0) return -1;
    int result = 0;
    for (size_t i = 0; !result && i < sizeof rules / sizeof rules[0]; ++i)
        result = allow(ruleset, rules[i].path, rules[i].access);
    if (!result) result = prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    if (!result) result = (int)syscall(SYS_landlock_restrict_self, ruleset, 0);
    close(ruleset);
    return result;
}

static void shell(const char *terminal)
{
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, NULL);
    signal(SIGPIPE, SIG_DFL);
    if (setsid() < 0) _exit(126);
    int fd = open(terminal, O_RDWR);
    if (fd < 0 || ioctl(fd, TIOCSCTTY, 0) < 0 || dup2(fd, 0) < 0 || dup2(fd, 1) < 0 || dup2(fd, 2) < 0) _exit(126);
    if (fd > 2) close(fd);
    struct winsize size = {.ws_row = 24, .ws_col = 80};
    ioctl(0, TIOCSWINSZ, &size);
    if (restrict_self()) {
        fprintf(stderr, "diagshell: cannot restrict the shell: %s\n", strerror(errno));
        _exit(126);
    }
    if (chdir("/tmp")) _exit(126);
    const char *id = getenv("OPENWAVE_BOOT_ID");
    char boot[64];
    snprintf(boot, sizeof boot, "OPENWAVE_BOOT_ID=%.32s", id ? id : "");
    char *const arguments[] = {"sh", "-i", NULL};
    char *const environment[] = {"PATH=/bin", "HOME=/tmp", "TERM=vt100", "PS1=openwave:\\w\\$ ", boot, NULL};
    execve(SHELL, arguments, environment);
    fprintf(stderr, "diagshell: cannot run %s: %s\n", SHELL, strerror(errno));
    _exit(127);
}

static int write_all(int fd, const char *data, size_t size)
{
    while (size) {
        ssize_t written = write(fd, data, size);
        if (written < 0) {
            if (errno == EINTR) continue;
            if (errno != EAGAIN) return -1;
            struct pollfd ready = {.fd = fd, .events = POLLOUT};
            if (poll(&ready, 1, -1) < 0 && errno != EINTR) return -1;
            continue;
        }
        data += written;
        size -= (size_t)written;
    }
    return 0;
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    int master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (master < 0 || grantpt(master) || unlockpt(master) || fcntl(master, F_SETFL, O_NONBLOCK)) {
        perror("diagshell: cannot create a terminal");
        return 1;
    }
    const char *terminal = ptsname(master);
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    sigaddset(&mask, SIGTERM);
    sigprocmask(SIG_BLOCK, &mask, NULL);
    int signals = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
    if (!terminal || signals < 0) {
        perror("diagshell: cannot start");
        return 1;
    }
    pid_t child = fork();
    if (child < 0) {
        perror("diagshell: fork");
        return 1;
    }
    if (!child) shell(terminal);
    char input[4096], output[4096];
    size_t pending = 0;
    int running = 1;
    while (running) {
        struct pollfd fds[3] = {{.fd = pending ? -1 : 0, .events = POLLIN},
                                {.fd = master, .events = POLLIN | (pending ? POLLOUT : 0)},
                                {.fd = signals, .events = POLLIN}};
        if (poll(fds, 3, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (fds[2].revents & POLLIN) {
            struct signalfd_siginfo info;
            if (read(signals, &info, sizeof info) == (ssize_t)sizeof info && info.ssi_signo == SIGTERM) break;
            pid_t done;
            while ((done = waitpid(-1, NULL, WNOHANG)) > 0)
                if (done == child) running = 0;
        }
        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t got = read(0, input, sizeof input);
            if (got > 0) pending = (size_t)got;
            else if (!got || (errno != EAGAIN && errno != EINTR)) break;
        }
        if (pending) {
            ssize_t written = write(master, input, pending);
            if (written > 0) {
                pending -= (size_t)written;
                memmove(input, input + written, pending);
            } else if (written < 0 && errno != EAGAIN && errno != EINTR) pending = 0;
        }
        ssize_t got;
        int rounds = running ? 1 : 64;
        while (rounds-- && (got = read(master, output, sizeof output)) > 0)
            if (write_all(1, output, (size_t)got)) {
                running = 0;
                break;
            }
    }
    kill(-child, SIGKILL);
    return 0;
}
