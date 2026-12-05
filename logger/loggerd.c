#define _GNU_SOURCE
#include "openwave/logger.h"
#include "record.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifndef SO_PASSSEC
#define SO_PASSSEC 34
#endif
#ifndef SCM_SECURITY
#define SCM_SECURITY 0x03
#endif

#define CURRENT_NAME "current.jsonl"
#define BUCKET_MAX 128
#define LINE_MAX_BYTES 8192
#define DRAIN_BATCH 256
#define KMSG_RECORD_MAX 8192
#define FAILED_MAX 64

typedef struct {
    char name[64];
    double tokens;
    int64_t refilled;
    uint64_t dropped;
} Bucket;

typedef struct {
    const char *socket_path;
    const char *directory;
    uint64_t segment_bytes;
    unsigned segments;
    double rate;
    double burst;
    int sync_ms;
    int sock;
    int dir_fd;
    int current_fd;
    uint64_t current_size;
    uint64_t next_index;
    int need_newline;
    int dirty;
    int64_t last_sync;
    int storage_failed;
    uint64_t storage_lost;
    char boot[40];
    uint64_t seq;
    Bucket buckets[BUCKET_MAX];
    size_t bucket_count;
    Bucket overflow;
    uint64_t received;
    uint64_t rejected;
    const char *kmsg_path;
    const char *state_dir;
    const char *openrc_dir;
    int kmsg_fd;
    uint64_t kmsg_seq;
    int kmsg_dirty;
    int inotify_fd;
    int openrc_watch;
    int failed_watch;
    char failed[FAILED_MAX][64];
    size_t failed_count;
} Daemon;

static int64_t monotonic_us(void)
{
    return openwave_log_monotonic_us();
}

static void wall_time(char *out, size_t size)
{
    struct timespec now;
    struct tm parts;
    clock_gettime(CLOCK_REALTIME, &now);
    gmtime_r(&now.tv_sec, &parts);
    char base[24];
    if (!strftime(base, sizeof base, "%Y-%m-%dT%H:%M:%S", &parts)) base[0] = 0;
    snprintf(out, size, "%.23s.%03dZ", base, (int)((now.tv_nsec / 1000000) % 1000));
}

static void read_boot_id(Daemon *d)
{
    snprintf(d->boot, sizeof d->boot, "unknown");
    int fd = open("/proc/sys/kernel/random/boot_id", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    char text[64] = {0};
    ssize_t count = read(fd, text, sizeof text - 1);
    close(fd);
    if (count <= 0) return;
    size_t length = 0;
    while (length < (size_t)count && length < sizeof d->boot - 1 && text[length] != '\n') length++;
    memcpy(d->boot, text, length);
    d->boot[length] = 0;
}

static int write_all(int fd, const char *data, size_t length)
{
    while (length) {
        ssize_t count = write(fd, data, length);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return -1;
        data += count;
        length -= (size_t)count;
    }
    return 0;
}

static int segment_index(const char *name, uint64_t *index)
{
    unsigned long long value;
    char tail[8];
    if (strlen(name) != 8 + 16 + 6 || strncmp(name, "segment-", 8)) return 0;
    if (sscanf(name, "segment-%16llu%7s", &value, tail) != 2 || strcmp(tail, ".jsonl")) return 0;
    *index = value;
    return 1;
}

static int compare_index(const void *left, const void *right)
{
    uint64_t a = *(const uint64_t *)left, b = *(const uint64_t *)right;
    return a < b ? -1 : a > b;
}

static size_t list_segments(Daemon *d, uint64_t **out)
{
    *out = NULL;
    int fd = openat(d->dir_fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return 0;
    DIR *dir = fdopendir(fd);
    if (!dir) { close(fd); return 0; }
    size_t count = 0, capacity = 0;
    uint64_t *items = NULL;
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        uint64_t index;
        if (!segment_index(entry->d_name, &index)) continue;
        if (count == capacity) {
            capacity = capacity ? capacity * 2 : 16;
            uint64_t *grown = realloc(items, capacity * sizeof *items);
            if (!grown) break;
            items = grown;
        }
        items[count++] = index;
    }
    closedir(dir);
    if (count) qsort(items, count, sizeof *items, compare_index);
    *out = items;
    return count;
}

static void prune(Daemon *d)
{
    uint64_t *items;
    size_t count = list_segments(d, &items);
    size_t keep = d->segments > 1 ? d->segments - 1 : 0;
    for (size_t i = 0; count > keep && i < count - keep; ++i) {
        char name[64];
        snprintf(name, sizeof name, "segment-%016llu.jsonl", (unsigned long long)items[i]);
        unlinkat(d->dir_fd, name, 0);
    }
    free(items);
}

static void recover_tail(Daemon *d)
{
    int fd = openat(d->dir_fd, CURRENT_NAME, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return;
    struct stat st;
    if (fstat(fd, &st) || st.st_size <= 0) { close(fd); return; }
    char tail[LINE_MAX_BYTES + 1];
    off_t start = st.st_size > LINE_MAX_BYTES ? st.st_size - LINE_MAX_BYTES : 0;
    ssize_t count = pread(fd, tail, (size_t)(st.st_size - start), start);
    close(fd);
    if (count <= 0) return;
    tail[count] = 0;
    if (tail[count - 1] != '\n') d->need_newline = 1;
    ssize_t end = count - 1;
    while (end >= 0 && tail[end] != '\n') end--;
    if (end < 0) return;
    tail[end] = 0;
    char *line = strrchr(tail, '\n');
    line = line ? line + 1 : tail;
    OwRecord record;
    if (ow_record_parse(line, &record) && !strcmp(record.boot, d->boot)) d->seq = record.seq;
}

static int open_current(Daemon *d)
{
    d->current_fd = openat(d->dir_fd, CURRENT_NAME, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0640);
    if (d->current_fd < 0) return -1;
    struct stat st;
    d->current_size = fstat(d->current_fd, &st) ? 0 : (uint64_t)st.st_size;
    return 0;
}

static void sync_now(Daemon *d)
{
    if (d->current_fd >= 0 && d->dirty) fdatasync(d->current_fd);
    d->dirty = 0;
    d->last_sync = monotonic_us();
}

static void rotate(Daemon *d)
{
    sync_now(d);
    close(d->current_fd);
    d->current_fd = -1;
    char name[64];
    snprintf(name, sizeof name, "segment-%016llu.jsonl", (unsigned long long)d->next_index++);
    if (renameat(d->dir_fd, CURRENT_NAME, d->dir_fd, name))
        fprintf(stderr, "loggerd: cannot rotate %s: %s\n", CURRENT_NAME, strerror(errno));
    prune(d);
    d->need_newline = 0;
    open_current(d);
}

static void emit(Daemon *d, const OwRecord *record);

static void store(Daemon *d, const char *line, size_t length)
{
    if (d->current_fd < 0 && open_current(d)) {
        if (!d->storage_failed) fprintf(stderr, "loggerd: cannot open %s: %s\n", CURRENT_NAME, strerror(errno));
        d->storage_failed = 1;
        d->storage_lost++;
        return;
    }
    if (d->current_size && d->current_size + length > d->segment_bytes) rotate(d);
    if (d->current_fd < 0) { d->storage_failed = 1; d->storage_lost++; return; }
    if (d->need_newline) {
        if (write_all(d->current_fd, "\n", 1) == 0) { d->need_newline = 0; d->current_size++; }
    }
    struct stat before;
    off_t start = fstat(d->current_fd, &before) ? -1 : before.st_size;
    if (d->need_newline || write_all(d->current_fd, line, length)) {
        struct stat after;
        if (start >= 0 && !fstat(d->current_fd, &after) && after.st_size > start) {
            d->need_newline = 1;
            d->current_size = (uint64_t)after.st_size;
        }
        if (!d->storage_failed) fprintf(stderr, "loggerd: cannot store events: %s\n", strerror(errno));
        d->storage_failed = 1;
        d->storage_lost++;
        return;
    }
    d->current_size += length;
    d->dirty = 1;
    if (d->storage_failed) {
        uint64_t lost = d->storage_lost;
        d->storage_failed = 0;
        d->storage_lost = 0;
        fprintf(stderr, "loggerd: storage recovered after losing %llu events\n", (unsigned long long)lost);
        OwRecord record;
        ow_record_init(&record);
        snprintf(record.code, sizeof record.code, "logger.storage");
        snprintf(record.status, sizeof record.status, "recovered");
        snprintf(record.message, sizeof record.message, "Storage is writable again");
        record.storage_lost = (int64_t)lost;
        record.severity = OPENWAVE_LOG_WARNING;
        emit(d, &record);
    }
}

static void emit(Daemon *d, const OwRecord *input)
{
    OwRecord record = *input;
    record.version = OPENWAVE_LOGGER_SCHEMA;
    snprintf(record.boot, sizeof record.boot, "%s", d->boot);
    record.seq = ++d->seq;
    record.mono_us = monotonic_us();
    wall_time(record.wall, sizeof record.wall);
    if (!record.source[0]) {
        snprintf(record.source, sizeof record.source, "logger");
        record.pid = getpid();
        record.uid = (int64_t)getuid();
    }
    char line[LINE_MAX_BYTES];
    size_t length = ow_record_format(&record, line, sizeof line);
    if (length) store(d, line, length);
}

static Bucket *bucket_for(Daemon *d, const char *source)
{
    for (size_t i = 0; i < d->bucket_count; ++i)
        if (!strcmp(d->buckets[i].name, source)) return &d->buckets[i];
    Bucket *bucket = d->bucket_count < BUCKET_MAX ? &d->buckets[d->bucket_count++] : &d->overflow;
    if (bucket != &d->overflow) {
        snprintf(bucket->name, sizeof bucket->name, "%s", source);
        bucket->tokens = d->burst;
        bucket->refilled = monotonic_us();
    }
    return bucket;
}

static int admit(Daemon *d, Bucket *bucket)
{
    int64_t now = monotonic_us();
    double elapsed = (double)(now - bucket->refilled) / 1e6;
    bucket->refilled = now;
    bucket->tokens += elapsed * d->rate;
    if (bucket->tokens > d->burst) bucket->tokens = d->burst;
    if (bucket->tokens < 1.0) { bucket->dropped++; return 0; }
    bucket->tokens -= 1.0;
    return 1;
}

static void source_name(const char *context, uid_t uid, int have_credentials, char *out, size_t size)
{
    if (context && *context) {
        const char *first = strchr(context, ':');
        const char *second = first ? strchr(first + 1, ':') : NULL;
        const char *third = second ? strchr(second + 1, ':') : NULL;
        if (second) {
            const char *type = second + 1;
            size_t length = third ? (size_t)(third - type) : strlen(type);
            if (length > 9 && !strncmp(type, "openwave_", 9)) { type += 9; length -= 9; }
            if (length > 2 && !strncmp(type + length - 2, "_t", 2)) length -= 2;
            if (length >= size) length = size - 1;
            memcpy(out, type, length);
            out[length] = 0;
            for (size_t i = 0; i < length; ++i) if (out[i] == '_') out[i] = '-';
            return;
        }
    }
    if (have_credentials) snprintf(out, size, "uid-%u", (unsigned)uid);
    else snprintf(out, size, "unknown");
}

static void handle(Daemon *d, char *data, size_t length, const struct ucred *credentials, const char *context)
{
    d->received++;
    OwRecord record;
    ow_record_init(&record);
    if (!ow_record_from_datagram(data, length, &record)) { d->rejected++; return; }
    source_name(context, credentials ? credentials->uid : 0, credentials != NULL, record.source, sizeof record.source);
    if (credentials) { record.pid = credentials->pid; record.uid = credentials->uid; }
    else { record.pid = -1; record.uid = -1; }
    if (context) snprintf(record.context, sizeof record.context, "%s", context);
    Bucket *bucket = bucket_for(d, record.source);
    if (!admit(d, bucket)) return;
    if (bucket->dropped) { record.rate_dropped = (int64_t)bucket->dropped; bucket->dropped = 0; }
    emit(d, &record);
}

static void drain(Daemon *d)
{
    for (int round = 0; round < DRAIN_BATCH; ++round) {
        char data[OPENWAVE_LOGGER_DATAGRAM_MAX + 1];
        char control[CMSG_SPACE(sizeof(struct ucred)) + CMSG_SPACE(256)];
        struct iovec vector = {data, OPENWAVE_LOGGER_DATAGRAM_MAX};
        struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof control};
        ssize_t count = recvmsg(d->sock, &message, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        if (count < 0) {
            if (errno == EINTR) continue;
            return;
        }
        if (message.msg_flags & MSG_TRUNC) { d->rejected++; continue; }
        struct ucred credentials, *have = NULL;
        char context[257] = {0};
        int have_context = 0;
        for (struct cmsghdr *header = CMSG_FIRSTHDR(&message); header; header = CMSG_NXTHDR(&message, header)) {
            if (header->cmsg_level != SOL_SOCKET) continue;
            if (header->cmsg_type == SCM_CREDENTIALS && header->cmsg_len >= CMSG_LEN(sizeof credentials)) {
                memcpy(&credentials, CMSG_DATA(header), sizeof credentials);
                have = &credentials;
            } else if (header->cmsg_type == SCM_SECURITY) {
                size_t size = header->cmsg_len - CMSG_LEN(0);
                if (size >= sizeof context) size = sizeof context - 1;
                memcpy(context, CMSG_DATA(header), size);
                context[size] = 0;
                have_context = context[0] != 0;
            } else if (header->cmsg_type == SCM_RIGHTS) {
                int *fds = (int *)CMSG_DATA(header);
                size_t total = (header->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                for (size_t i = 0; i < total; ++i) close(fds[i]);
            }
        }
        data[count] = 0;
        handle(d, data, (size_t)count, have, have_context ? context : NULL);
    }
}

static int open_socket(Daemon *d)
{
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    if (strlen(d->socket_path) >= sizeof address.sun_path) { fprintf(stderr, "loggerd: socket path too long\n"); return -1; }
    strcpy(address.sun_path, d->socket_path);
    struct stat st;
    if (!lstat(d->socket_path, &st)) {
        if (!S_ISSOCK(st.st_mode)) { fprintf(stderr, "loggerd: %s exists and is not a socket\n", d->socket_path); return -1; }
        unlink(d->socket_path);
    }
    d->sock = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (d->sock < 0) { perror("loggerd: socket"); return -1; }
    int on = 1, buffer = 262144;
    setsockopt(d->sock, SOL_SOCKET, SO_PASSCRED, &on, sizeof on);
    setsockopt(d->sock, SOL_SOCKET, SO_PASSSEC, &on, sizeof on);
    setsockopt(d->sock, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof buffer);
    mode_t previous = umask(0177);
    int bound = bind(d->sock, (struct sockaddr *)&address, sizeof address);
    umask(previous);
    if (bound) { fprintf(stderr, "loggerd: bind %s: %s\n", d->socket_path, strerror(errno)); return -1; }
    if (chmod(d->socket_path, 0660)) { fprintf(stderr, "loggerd: chmod %s: %s\n", d->socket_path, strerror(errno)); return -1; }
    return 0;
}

static int open_directory(Daemon *d)
{
    d->dir_fd = open(d->directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (d->dir_fd < 0 && errno == ENOENT && !mkdir(d->directory, 0750))
        d->dir_fd = open(d->directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (d->dir_fd < 0) { fprintf(stderr, "loggerd: cannot open %s: %s\n", d->directory, strerror(errno)); return -1; }
    uint64_t *items;
    size_t count = list_segments(d, &items);
    d->next_index = count ? items[count - 1] + 1 : 1;
    free(items);
    prune(d);
    recover_tail(d);
    if (open_current(d)) fprintf(stderr, "loggerd: cannot open %s: %s\n", CURRENT_NAME, strerror(errno));
    return 0;
}

static int state_path(Daemon *d, const char *name, char *out, size_t size)
{
    return d->state_dir && snprintf(out, size, "%s/%s", d->state_dir, name) < (int)size;
}

static void save_state(Daemon *d, const char *name, const char *text)
{
    char path[PATH_MAX], temporary[PATH_MAX];
    if (!state_path(d, name, path, sizeof path) || snprintf(temporary, sizeof temporary, "%s.new", path) >= (int)sizeof temporary) return;
    int fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return;
    int okay = write_all(fd, text, strlen(text)) == 0;
    close(fd);
    if (!okay || rename(temporary, path)) unlink(temporary);
}

static int load_state(Daemon *d, const char *name, char *out, size_t size)
{
    char path[PATH_MAX];
    if (!state_path(d, name, path, sizeof path)) return 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return 0;
    ssize_t count = read(fd, out, size - 1);
    close(fd);
    if (count <= 0) return 0;
    out[count] = 0;
    return 1;
}

static void type_name(const char *context, char *out, size_t size)
{
    out[0] = 0;
    const char *first = strchr(context, ':');
    const char *second = first ? strchr(first + 1, ':') : NULL;
    if (!second) return;
    const char *type = second + 1;
    const char *end = strchr(type, ':');
    size_t length = end ? (size_t)(end - type) : strcspn(type, " ");
    if (length > 9 && !strncmp(type, "openwave_", 9)) { type += 9; length -= 9; }
    if (length > 2 && !strncmp(type + length - 2, "_t", 2)) length -= 2;
    if (length >= size) length = size - 1;
    memcpy(out, type, length);
    out[length] = 0;
    for (size_t i = 0; i < length; ++i) if (out[i] == '_') out[i] = '-';
}

static int field(const char *text, const char *key, char *out, size_t size)
{
    const char *at = text;
    size_t key_length = strlen(key);
    while ((at = strstr(at, key))) {
        if (at == text || at[-1] == ' ') break;
        at += key_length;
    }
    if (!at) return 0;
    at += key_length;
    size_t length;
    if (*at == '"') { at++; length = strcspn(at, "\""); }
    else length = strcspn(at, " ");
    if (length >= size) length = size - 1;
    memcpy(out, at, length);
    out[length] = 0;
    return 1;
}

static void kernel_record(Daemon *d, OwRecord *record)
{
    snprintf(record->source, sizeof record->source, "kernel");
    snprintf(record->context, sizeof record->context, "kernel");
    record->pid = 0;
    record->uid = 0;
    Bucket *bucket = bucket_for(d, record->source);
    if (!admit(d, bucket)) return;
    if (bucket->dropped) { record->rate_dropped = (int64_t)bucket->dropped; bucket->dropped = 0; }
    emit(d, record);
}

static void kernel_denial(Daemon *d, const char *text)
{
    char permissions[128] = "", pid[32] = "", command[64] = "", object[256] = "", source[256] = "", target[256] = "";
    char klass[64] = "", permissive[8] = "", domain[64], target_type[64];
    const char *open_brace = strchr(text, '{'), *close_brace = open_brace ? strchr(open_brace, '}') : NULL;
    if (open_brace && close_brace) {
        size_t length = (size_t)(close_brace - open_brace - 1);
        if (length >= sizeof permissions) length = sizeof permissions - 1;
        memcpy(permissions, open_brace + 1, length);
        permissions[length] = 0;
        char *start = permissions;
        while (*start == ' ') start++;
        memmove(permissions, start, strlen(start) + 1);
        size_t end = strlen(permissions);
        while (end && permissions[end - 1] == ' ') permissions[--end] = 0;
    }
    field(text, "pid=", pid, sizeof pid);
    field(text, "comm=", command, sizeof command);
    if (!field(text, "path=", object, sizeof object)) field(text, "name=", object, sizeof object);
    field(text, "scontext=", source, sizeof source);
    field(text, "tcontext=", target, sizeof target);
    field(text, "tclass=", klass, sizeof klass);
    field(text, "permissive=", permissive, sizeof permissive);
    type_name(source, domain, sizeof domain);
    type_name(target, target_type, sizeof target_type);
    OwRecord record;
    ow_record_init(&record);
    int allowed = !strcmp(permissive, "1");
    snprintf(record.code, sizeof record.code, allowed ? "selinux.permissive" : "selinux.denied");
    record.severity = allowed ? OPENWAVE_LOG_NOTICE : OPENWAVE_LOG_WARNING;
    snprintf(record.stage, sizeof record.stage, "%s", domain[0] ? domain : "unknown");
    snprintf(record.status, sizeof record.status, "%s", klass[0] ? klass : "unknown");
    if (pid[0]) record.process = strtoll(pid, NULL, 10);
    snprintf(record.message, sizeof record.message, "%s [%s] %s { %s } on %s%s%s%s, target %s",
             command[0] ? command : "unknown", domain[0] ? domain : "unknown", allowed ? "would be denied" : "was denied",
             permissions, klass, object[0] ? " \"" : "", object, object[0] ? "\"" : "", target_type[0] ? target_type : "unknown");
    kernel_record(d, &record);
}

static void kernel_message(Daemon *d, const char *text, int priority)
{
    if (strstr(text, "avc:  denied")) { kernel_denial(d, text); return; }
    const char *code = NULL;
    if (strstr(text, " segfault at ") || !strncmp(text, "traps: ", 7) || strstr(text, "general protection fault")) code = "process.crash";
    else if (strstr(text, "Out of memory: Killed process") || strstr(text, "oom-kill:")) code = "process.oom";
    else if (priority <= 2) code = "kernel.critical";
    if (!code) return;
    OwRecord record;
    ow_record_init(&record);
    snprintf(record.code, sizeof record.code, "%s", code);
    record.severity = priority <= 2 ? OPENWAVE_LOG_CRITICAL : OPENWAVE_LOG_ERROR;
    snprintf(record.message, sizeof record.message, "%s", text);
    kernel_record(d, &record);
}

static void kernel_line(Daemon *d, char *line)
{
    if (line[0] == ' ' || !line[0]) return;
    char *body = strchr(line, ';');
    if (!body) return;
    *body++ = 0;
    unsigned long long prefix = 0, seq = 0;
    if (sscanf(line, "%llu,%llu", &prefix, &seq) != 2) return;
    if (seq <= d->kmsg_seq && d->kmsg_seq) return;
    d->kmsg_seq = seq;
    d->kmsg_dirty = 1;
    kernel_message(d, body, (int)(prefix & 7));
}

static void drain_kernel(Daemon *d)
{
    for (int round = 0; round < DRAIN_BATCH && d->kmsg_fd >= 0; ++round) {
        char data[KMSG_RECORD_MAX + 1];
        ssize_t count = read(d->kmsg_fd, data, KMSG_RECORD_MAX);
        if (count < 0 && errno == EPIPE) continue;
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        data[count] = 0;
        for (char *save = NULL, *line = strtok_r(data, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
            kernel_line(d, line);
    }
    if (d->kmsg_dirty) {
        char text[128];
        snprintf(text, sizeof text, "%s %llu\n", d->boot, (unsigned long long)d->kmsg_seq);
        save_state(d, "kernel.seq", text);
        d->kmsg_dirty = 0;
    }
}

static void open_kernel(Daemon *d)
{
    d->kmsg_fd = -1;
    if (!d->kmsg_path || !strcmp(d->kmsg_path, "none")) return;
    char text[128], boot[64];
    unsigned long long seq;
    if (load_state(d, "kernel.seq", text, sizeof text) && sscanf(text, "%63s %llu", boot, &seq) == 2 && !strcmp(boot, d->boot))
        d->kmsg_seq = seq;
    int fd = open(d->kmsg_path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    struct stat st;
    if (fd >= 0 && !fstat(fd, &st) && S_ISFIFO(st.st_mode)) { close(fd); fd = open(d->kmsg_path, O_RDWR | O_NONBLOCK | O_CLOEXEC); }
    if (fd < 0) { fprintf(stderr, "loggerd: cannot read the kernel log %s: %s\n", d->kmsg_path, strerror(errno)); return; }
    d->kmsg_fd = fd;
}

static int failed_known(Daemon *d, const char *name)
{
    for (size_t i = 0; i < d->failed_count; ++i) if (!strcmp(d->failed[i], name)) return 1;
    return 0;
}

static void save_failed(Daemon *d)
{
    char text[FAILED_MAX * 66 + 64];
    size_t used = (size_t)snprintf(text, sizeof text, "%s\n", d->boot);
    for (size_t i = 0; i < d->failed_count && used < sizeof text; ++i)
        used += (size_t)snprintf(text + used, sizeof text - used, "%s\n", d->failed[i]);
    save_state(d, "services.failed", text);
}

static void scan_failed(Daemon *d)
{
    char path[PATH_MAX];
    if (snprintf(path, sizeof path, "%s/failed", d->openrc_dir) >= (int)sizeof path) return;
    DIR *dir = opendir(path);
    if (!dir) return;
    if (d->failed_watch < 0 && d->inotify_fd >= 0)
        d->failed_watch = inotify_add_watch(d->inotify_fd, path, IN_CREATE | IN_MOVED_TO);
    struct dirent *entry;
    int changed = 0;
    while ((entry = readdir(dir))) {
        if (entry->d_name[0] == '.' || failed_known(d, entry->d_name) || strlen(entry->d_name) >= 64) continue;
        if (d->failed_count < FAILED_MAX) snprintf(d->failed[d->failed_count++], 64, "%s", entry->d_name);
        changed = 1;
        OwRecord record;
        ow_record_init(&record);
        snprintf(record.source, sizeof record.source, "openrc");
        snprintf(record.context, sizeof record.context, "openrc");
        record.pid = 0;
        record.uid = 0;
        snprintf(record.code, sizeof record.code, "service.failed");
        record.severity = OPENWAVE_LOG_ERROR;
        snprintf(record.stage, sizeof record.stage, "%.64s", entry->d_name);
        snprintf(record.status, sizeof record.status, "failed");
        snprintf(record.message, sizeof record.message, "OpenRC service %s failed; see source=kernel for SELinux denials at the same time", entry->d_name);
        Bucket *bucket = bucket_for(d, record.source);
        if (admit(d, bucket)) emit(d, &record);
    }
    closedir(dir);
    if (changed) save_failed(d);
}

static void open_services(Daemon *d)
{
    d->inotify_fd = -1;
    d->openrc_watch = d->failed_watch = -1;
    if (!d->openrc_dir || !strcmp(d->openrc_dir, "none")) return;
    char text[FAILED_MAX * 66 + 64];
    if (load_state(d, "services.failed", text, sizeof text)) {
        char *save = NULL, *line = strtok_r(text, "\n", &save);
        if (line && !strcmp(line, d->boot))
            while ((line = strtok_r(NULL, "\n", &save)) && d->failed_count < FAILED_MAX)
                snprintf(d->failed[d->failed_count++], 64, "%.63s", line);
    }
    d->inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (d->inotify_fd >= 0) d->openrc_watch = inotify_add_watch(d->inotify_fd, d->openrc_dir, IN_CREATE | IN_MOVED_TO);
    scan_failed(d);
}

static void drain_services(Daemon *d)
{
    char data[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    int rescan = 0;
    ssize_t count;
    while ((count = read(d->inotify_fd, data, sizeof data)) > 0) {
        for (char *at = data; at < data + count;) {
            struct inotify_event *event = (struct inotify_event *)at;
            if (event->wd == d->failed_watch || (event->len && !strcmp(event->name, "failed"))) rescan = 1;
            if (event->mask & IN_IGNORED && event->wd == d->failed_watch) d->failed_watch = -1;
            at += sizeof *event + event->len;
        }
    }
    if (rescan) scan_failed(d);
}

static void usage(void)
{
    fprintf(stderr, "Usage: loggerd [--socket PATH] [--directory DIR] [--segment-bytes N] [--segments N]\n"
                    "               [--rate EVENTS_PER_SECOND] [--burst EVENTS] [--sync-ms MS]\n"
                    "               [--kmsg PATH|none] [--state DIR] [--openrc DIR|none]\n");
}

static int parse_number(const char *text, unsigned long long minimum, unsigned long long maximum, unsigned long long *out)
{
    char *end;
    errno = 0;
    unsigned long long value = strtoull(text, &end, 10);
    if (errno || *end || end == text || value < minimum || value > maximum) return 0;
    *out = value;
    return 1;
}

int main(int argc, char **argv)
{
    Daemon d = {
        .socket_path = OPENWAVE_LOGGER_SOCKET, .directory = OPENWAVE_LOGGER_DIRECTORY,
        .segment_bytes = 1024 * 1024, .segments = 4, .rate = 200, .burst = 1000, .sync_ms = 1000,
        .sock = -1, .dir_fd = -1, .current_fd = -1,
        .kmsg_path = "/dev/kmsg", .state_dir = "/run/openwave/logger", .openrc_dir = "/run/openrc",
        .kmsg_fd = -1, .inotify_fd = -1, .openrc_watch = -1, .failed_watch = -1,
    };
    static const struct option options[] = {
        {"socket", required_argument, 0, 's'}, {"directory", required_argument, 0, 'd'},
        {"segment-bytes", required_argument, 0, 'b'}, {"segments", required_argument, 0, 'n'},
        {"rate", required_argument, 0, 'r'}, {"burst", required_argument, 0, 'u'},
        {"sync-ms", required_argument, 0, 'y'}, {"kmsg", required_argument, 0, 'k'},
        {"state", required_argument, 0, 't'}, {"openrc", required_argument, 0, 'o'},
        {"help", no_argument, 0, 'h'}, {0, 0, 0, 0},
    };
    int option;
    unsigned long long value;
    while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
        switch (option) {
        case 's': d.socket_path = optarg; break;
        case 'd': d.directory = optarg; break;
        case 'b': if (!parse_number(optarg, 16384, 1ULL << 30, &value)) { usage(); return 2; } d.segment_bytes = value; break;
        case 'n': if (!parse_number(optarg, 2, 64, &value)) { usage(); return 2; } d.segments = (unsigned)value; break;
        case 'r': if (!parse_number(optarg, 1, 100000, &value)) { usage(); return 2; } d.rate = (double)value; break;
        case 'u': if (!parse_number(optarg, 1, 1000000, &value)) { usage(); return 2; } d.burst = (double)value; break;
        case 'y': if (!parse_number(optarg, 10, 60000, &value)) { usage(); return 2; } d.sync_ms = (int)value; break;
        case 'k': d.kmsg_path = optarg; break;
        case 't': d.state_dir = optarg; break;
        case 'o': d.openrc_dir = optarg; break;
        case 'h': usage(); return 0;
        default: usage(); return 2;
        }
    }
    if (optind != argc) { usage(); return 2; }
    umask(0027);
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGTERM);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGHUP);
    sigprocmask(SIG_BLOCK, &signals, NULL);
    signal(SIGPIPE, SIG_IGN);
    int signal_fd = signalfd(-1, &signals, SFD_CLOEXEC | SFD_NONBLOCK);
    if (signal_fd < 0) { perror("loggerd: signalfd"); return 1; }
    read_boot_id(&d);
    if (open_directory(&d) || open_socket(&d)) return 1;
    d.last_sync = monotonic_us();
    OwRecord record;
    ow_record_init(&record);
    snprintf(record.code, sizeof record.code, "logger.start");
    snprintf(record.status, sizeof record.status, "running");
    snprintf(record.message, sizeof record.message, "Logger started");
    emit(&d, &record);
    open_kernel(&d);
    drain_kernel(&d);
    open_services(&d);
    sync_now(&d);
    int running = 1;
    while (running) {
        int timeout = -1;
        if (d.dirty) {
            int64_t due = d.last_sync + (int64_t)d.sync_ms * 1000 - monotonic_us();
            timeout = due <= 0 ? 0 : (int)((due + 999) / 1000);
        }
        struct pollfd fds[4] = {{d.sock, POLLIN, 0}, {signal_fd, POLLIN, 0}, {d.kmsg_fd, POLLIN, 0}, {d.inotify_fd, POLLIN, 0}};
        int ready = poll(fds, 4, timeout);
        if (ready < 0 && errno != EINTR) { perror("loggerd: poll"); break; }
        if (ready > 0 && fds[1].revents) {
            struct signalfd_siginfo info;
            while (read(signal_fd, &info, sizeof info) == sizeof info)
                if (info.ssi_signo == SIGTERM || info.ssi_signo == SIGINT) running = 0;
        }
        if (ready > 0 && (fds[0].revents & POLLIN)) drain(&d);
        if (ready > 0 && (fds[2].revents & POLLIN)) drain_kernel(&d);
        if (ready > 0 && (fds[3].revents & POLLIN)) drain_services(&d);
        if (d.dirty && monotonic_us() - d.last_sync >= (int64_t)d.sync_ms * 1000) sync_now(&d);
    }
    drain(&d);
    ow_record_init(&record);
    snprintf(record.code, sizeof record.code, "logger.stop");
    snprintf(record.status, sizeof record.status, "stopped");
    snprintf(record.message, sizeof record.message, "Logger stopped after %llu events (%llu rejected)",
             (unsigned long long)d.received, (unsigned long long)d.rejected);
    emit(&d, &record);
    sync_now(&d);
    unlink(d.socket_path);
    return 0;
}
