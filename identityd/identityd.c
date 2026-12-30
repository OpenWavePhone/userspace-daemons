#define _GNU_SOURCE
#include "identity.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef OPENWAVE_CLIENT_EXECUTABLE
#define OPENWAVE_CLIENT_EXECUTABLE "/System/Services/openwave-register-service-identity"
#endif
#ifndef OPENWAVE_IDLE_MILLISECONDS
#define OPENWAVE_IDLE_MILLISECONDS 30000
#endif
#define LISTEN_FD 3
#define REQUEST_LIMIT 128

static int read_file(const char *path, char *buffer, size_t capacity)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    size_t used = 0;
    while (used + 1 < capacity) {
        ssize_t count = read(fd, buffer + used, capacity - used - 1);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) { close(fd); return -1; }
        if (!count) break;
        used += (size_t)count;
    }
    close(fd);
    buffer[used] = '\0';
    return (int)used;
}

static int parse_pid(const char *text, pid_t *pid)
{
    char *end = NULL;
    errno = 0;
    long value = strtol(text, &end, 10);
    if (errno || end == text || value < 2 || value > INT_MAX || *end) return -1;
    *pid = (pid_t)value;
    return 0;
}

static unsigned long long process_start(pid_t pid)
{
    char path[64], text[4096];
    snprintf(path, sizeof(path), "%s/%ld/stat", OPENWAVE_PROC_DIR, (long)pid);
    if (read_file(path, text, sizeof(text)) <= 0) return 0;
    char *end = strrchr(text, ')');
    if (!end || end[1] != ' ') return 0;
    char *save = NULL;
    char *field = strtok_r(end + 2, " \t\r\n", &save);
    for (int index = 0; field; ++index, field = strtok_r(NULL, " \t\r\n", &save)) {
        if (index == 19) {
            char *number_end = NULL;
            errno = 0;
            unsigned long long ticks = strtoull(field, &number_end, 10);
            return errno || number_end == field || *number_end ? 0 : ticks;
        }
    }
    return 0;
}

static int process_has_uid(pid_t pid, uid_t expected)
{
    char path[64], text[4096];
    snprintf(path, sizeof(path), "%s/%ld/status", OPENWAVE_PROC_DIR, (long)pid);
    if (read_file(path, text, sizeof(text)) <= 0) return 0;
    char *line = text;
    while (line && *line) {
        char *next = strchr(line, '\n');
        if (next) *next++ = '\0';
        if (!strncmp(line, "Uid:", 4)) {
            unsigned real, effective, saved, filesystem;
            return sscanf(line + 4, "%u %u %u %u", &real, &effective, &saved, &filesystem) == 4
                && real == expected && effective == expected && saved == expected && filesystem == expected;
        }
        line = next;
    }
    return 0;
}

static int process_has_executable(pid_t pid, const char *executable)
{
    char path[64], actual[PATH_MAX + 1];
    snprintf(path, sizeof(path), "%s/%ld/exe", OPENWAVE_PROC_DIR, (long)pid);
    ssize_t length = readlink(path, actual, sizeof(actual) - 1);
    if (length < 0) return 0;
    actual[length] = '\0';
    return !strcmp(actual, executable);
}

static int process_cgroup(pid_t pid, char *out, size_t capacity)
{
    char path[64], text[2048];
    snprintf(path, sizeof(path), "%s/%ld/cgroup", OPENWAVE_PROC_DIR, (long)pid);
    if (read_file(path, text, sizeof(text)) <= 0) return -1;
    char *line = text;
    while (line && *line) {
        char *next = strchr(line, '\n');
        if (next) *next++ = '\0';
        if (!strncmp(line, "0::", 3)) {
            if (strlen(line + 3) >= capacity) return -1;
            strcpy(out, line + 3);
            return 0;
        }
        line = next;
    }
    return -1;
}

static int expected_cgroup(const struct service_identity *service, char *out, size_t capacity)
{
    int length;
    if (service->scope == IDENTITY_SYSTEM)
        length = snprintf(out, capacity, "/system.slice/%s", service->unit);
    else
        length = snprintf(out, capacity, "/user.slice/user-%u.slice/user@%u.service/app.slice/%s",
                          (unsigned)service->process_uid, (unsigned)service->process_uid, service->unit);
    return length > 0 && (size_t)length < capacity ? 0 : -1;
}

static int caller_in_unit(const struct service_identity *service, const struct ucred *peer, const char *expected)
{
    char actual[PATH_MAX];
    return peer->uid == service->process_uid
        && process_has_executable(peer->pid, OPENWAVE_CLIENT_EXECUTABLE)
        && !process_cgroup(peer->pid, actual, sizeof(actual))
        && !strcmp(actual, expected);
}

static int open_runtime_directory(void)
{
    int dirfd = open(OPENWAVE_RUNTIME_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dirfd < 0) return -1;
    struct stat directory;
    if (fstat(dirfd, &directory) || !S_ISDIR(directory.st_mode) || directory.st_uid != OPENWAVE_OWNER_UID
        || (directory.st_mode & 0022)) {
        close(dirfd);
        errno = EPERM;
        return -1;
    }
    return dirfd;
}

/* Two shells share one record, so the second one has to wait until the first has ended. */
static int held_by_another_unit(const struct service_identity *service, const char *expected)
{
    char path[PATH_MAX], text[128], actual[PATH_MAX];
    long pid;
    unsigned uid;
    unsigned long long ticks;
    snprintf(path, sizeof(path), "%s/%s.identity", OPENWAVE_RUNTIME_DIR, service->record);
    return read_file(path, text, sizeof(text)) > 0 && sscanf(text, "%ld %u %llu", &pid, &uid, &ticks) == 3
        && pid > 1 && ticks && process_start((pid_t)pid) == ticks
        && (process_cgroup((pid_t)pid, actual, sizeof(actual)) || strcmp(actual, expected));
}

static int write_identity(const struct service_identity *service, pid_t pid, unsigned long long ticks)
{
    int dirfd = open_runtime_directory();
    if (dirfd < 0) return -1;
    char marker[NAME_MAX + 1], temporary[NAME_MAX + 1], content[96];
    snprintf(marker, sizeof(marker), "%s.identity", service->record);
    int content_len = snprintf(content, sizeof(content), "%ld %u %llu\n", (long)pid,
                               (unsigned)service->process_uid, ticks);
    if (content_len <= 0 || (size_t)content_len >= sizeof(content)) {
        close(dirfd);
        errno = EOVERFLOW;
        return -1;
    }
    int fd = -1;
    for (unsigned attempt = 0; attempt < 32; ++attempt) {
        snprintf(temporary, sizeof(temporary), ".%s.identity.%ld.%u", service->name, (long)getpid(), attempt);
        fd = openat(dirfd, temporary, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0 || errno != EEXIST) break;
    }
    if (fd < 0) {
        close(dirfd);
        return -1;
    }
    int failed = fchown(fd, OPENWAVE_OWNER_UID, OPENWAVE_OWNER_UID) || fchmod(fd, 0600);
    size_t written = 0;
    while (!failed && written < (size_t)content_len) {
        ssize_t count = write(fd, content + written, (size_t)content_len - written);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) { failed = 1; break; }
        written += (size_t)count;
    }
    if (!failed && (fchmod(fd, 0644) || fsync(fd))) failed = 1;
    int saved = errno;
    if (close(fd) && !failed) { failed = 1; saved = errno; }
    if (!failed && renameat(dirfd, temporary, dirfd, marker)) { failed = 1; saved = errno; }
    if (!failed && fsync(dirfd)) { failed = 1; saved = errno; }
    if (failed) unlinkat(dirfd, temporary, 0);
    close(dirfd);
    if (failed) {
        errno = saved ? saved : EIO;
        return -1;
    }
    return 0;
}

static int invalidate_identity(const struct service_identity *service)
{
    int dirfd = open_runtime_directory();
    if (dirfd < 0) return errno == ENOENT ? 0 : -1;
    char marker[NAME_MAX + 1];
    snprintf(marker, sizeof(marker), "%s.identity", service->record);
    int fd = openat(dirfd, marker, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0 && errno == ENOENT) {
        close(dirfd);
        return 0;
    }
    struct stat record;
    if (fd < 0 || fstat(fd, &record) || !S_ISREG(record.st_mode) || record.st_uid != OPENWAVE_OWNER_UID
        || (record.st_mode & 0022)) {
        int saved = errno ? errno : EPERM;
        if (fd >= 0) close(fd);
        close(dirfd);
        errno = saved;
        return -1;
    }
    close(fd);
    int failed = unlinkat(dirfd, marker, 0);
    int saved = errno;
    if (!failed && fsync(dirfd)) { failed = 1; saved = errno; }
    close(dirfd);
    if (failed) {
        errno = saved;
        return -1;
    }
    return 0;
}

static int handle_register(const struct service_identity *service, const struct ucred *peer, pid_t claimed)
{
    char expected[PATH_MAX], actual[PATH_MAX];
    if (expected_cgroup(service, expected, sizeof(expected)) || !caller_in_unit(service, peer, expected)
        || held_by_another_unit(service, expected)) return -1;
    unsigned long long ticks = process_start(claimed);
    if (!ticks || process_cgroup(claimed, actual, sizeof(actual)) || strcmp(actual, expected)
        || !process_has_uid(claimed, service->process_uid)
        || !process_has_executable(claimed, service->executable)
        || process_start(claimed) != ticks) return -1;
    return write_identity(service, claimed, ticks);
}

static int handle_invalidate(const struct service_identity *service, const struct ucred *peer)
{
    char expected[PATH_MAX];
    if (expected_cgroup(service, expected, sizeof(expected)) || !caller_in_unit(service, peer, expected)
        || held_by_another_unit(service, expected)) return -1;
    return invalidate_identity(service);
}

static int serve(int connection)
{
    struct ucred peer;
    socklen_t length = sizeof(peer);
    if (getsockopt(connection, SOL_SOCKET, SO_PEERCRED, &peer, &length) || length != sizeof(peer)) return -1;
    struct timeval timeout = {.tv_sec = 5};
    setsockopt(connection, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    char request[REQUEST_LIMIT];
    ssize_t count = recv(connection, request, sizeof(request) - 1, 0);
    if (count <= 0) return -1;
    request[count] = '\0';
    char *newline = strchr(request, '\n');
    if (!newline) return -1;
    *newline = '\0';
    char *save = NULL;
    char *verb = strtok_r(request, " ", &save);
    char *name = strtok_r(NULL, " ", &save);
    char *pid_text = strtok_r(NULL, " ", &save);
    if (!verb || !name) return -1;
    const struct service_identity *service = identity_find(name);
    if (!service) return -1;
    if (!strcmp(verb, "REGISTER")) {
        pid_t claimed;
        if (!pid_text || strtok_r(NULL, " ", &save) || parse_pid(pid_text, &claimed)) return -1;
        return handle_register(service, &peer, claimed);
    }
    if (!strcmp(verb, "INVALIDATE")) {
        if (pid_text) return -1;
        return handle_invalidate(service, &peer);
    }
    return -1;
}

int main(void)
{
    const char *listen_pid = getenv("LISTEN_PID");
    const char *listen_fds = getenv("LISTEN_FDS");
    if (!listen_pid || !listen_fds || (pid_t)atoi(listen_pid) != getpid() || atoi(listen_fds) != 1) {
        fprintf(stderr, "openwave-identityd must be started by its socket unit\n");
        return 1;
    }
    for (;;) {
        struct pollfd wait = {.fd = LISTEN_FD, .events = POLLIN};
        int ready = poll(&wait, 1, OPENWAVE_IDLE_MILLISECONDS);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) return 0;
        int connection = accept4(LISTEN_FD, NULL, NULL, SOCK_CLOEXEC);
        if (connection < 0) continue;
        const char *reply = serve(connection) ? "ERR\n" : "OK\n";
        send(connection, reply, strlen(reply), MSG_NOSIGNAL);
        close(connection);
    }
}
