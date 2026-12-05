#define _GNU_SOURCE
#include "openwave/logger.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define FIELD_VALUE_MAX 1024

static int logger_fd = -1;
static uint64_t dropped_events;

static const char *socket_path(void)
{
    const char *path = secure_getenv("OPENWAVE_LOGGER_SOCKET");
    return path && *path ? path : OPENWAVE_LOGGER_SOCKET;
}

int64_t openwave_log_monotonic_us(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) return 0;
    return (int64_t)now.tv_sec * 1000000 + now.tv_nsec / 1000;
}

uint64_t openwave_log_dropped(void)
{
    return __atomic_load_n(&dropped_events, __ATOMIC_RELAXED);
}

static int descriptor(void)
{
    int fd = __atomic_load_n(&logger_fd, __ATOMIC_ACQUIRE);
    if (fd >= 0) return fd;
    fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    int expected = -1;
    if (!__atomic_compare_exchange_n(&logger_fd, &expected, fd, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        close(fd);
        return expected;
    }
    return fd;
}

static int valid_key(const char *key)
{
    size_t length = 0;
    for (; key[length]; ++length) {
        char c = key[length];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return 0;
    }
    return length > 0 && length <= 32;
}

static size_t append_field(char *buffer, size_t used, const char *key, const char *value)
{
    if (!key || !value || !valid_key(key)) return used;
    size_t key_length = strlen(key);
    size_t value_length = strnlen(value, FIELD_VALUE_MAX);
    if (used + key_length + 3 > OPENWAVE_LOGGER_DATAGRAM_MAX) return used;
    size_t start = used;
    for (size_t i = 0; i < key_length; ++i) {
        char c = key[i];
        buffer[used++] = c >= 'a' && c <= 'z' ? (char)(c - 'a' + 'A') : c;
    }
    buffer[used++] = '=';
    size_t limit = OPENWAVE_LOGGER_DATAGRAM_MAX - 1;
    for (size_t i = 0; i < value_length && used < limit; ++i) {
        unsigned char c = (unsigned char)value[i];
        buffer[used++] = c < 0x20 || c == 0x7f ? ' ' : (char)c;
    }
    if (used >= OPENWAVE_LOGGER_DATAGRAM_MAX) return start;
    buffer[used++] = '\n';
    return used;
}

static void fallback(enum openwave_log_severity severity, const char *code, const char *message)
{
    if (severity < OPENWAVE_LOG_WARNING) return;
    fprintf(stderr, "logger unavailable: %s %s\n", code, message ? message : "");
}

int openwave_log(enum openwave_log_severity severity, const char *code, const char *message, ...)
{
    char buffer[OPENWAVE_LOGGER_DATAGRAM_MAX];
    char number[32];
    size_t used = 0;
    if (!code || !*code) return -1;
    if (severity > OPENWAVE_LOG_CRITICAL) severity = OPENWAVE_LOG_CRITICAL;
    used = append_field(buffer, used, "CODE", code);
    snprintf(number, sizeof number, "%d", (int)severity);
    used = append_field(buffer, used, "SEVERITY", number);
    snprintf(number, sizeof number, "%lld", (long long)openwave_log_monotonic_us());
    used = append_field(buffer, used, "MONO", number);
    uint64_t pending = openwave_log_dropped();
    if (pending) {
        snprintf(number, sizeof number, "%llu", (unsigned long long)pending);
        used = append_field(buffer, used, "DROPPED", number);
    }
    va_list fields;
    va_start(fields, message);
    for (;;) {
        const char *key = va_arg(fields, const char *);
        if (!key) break;
        const char *value = va_arg(fields, const char *);
        used = append_field(buffer, used, key, value);
    }
    va_end(fields);
    if (message) used = append_field(buffer, used, "MESSAGE", message);
    int fd = descriptor();
    if (fd < 0) {
        __atomic_add_fetch(&dropped_events, 1, __ATOMIC_RELAXED);
        fallback(severity, code, message);
        return -1;
    }
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    const char *path = socket_path();
    if (strlen(path) >= sizeof address.sun_path) return -1;
    strcpy(address.sun_path, path);
    ssize_t sent;
    int saved = errno;
    do sent = sendto(fd, buffer, used, MSG_DONTWAIT | MSG_NOSIGNAL, (struct sockaddr *)&address, sizeof address);
    while (sent < 0 && errno == EINTR);
    int failure = sent < 0 ? errno : 0;
    errno = saved;
    if (failure) {
        __atomic_add_fetch(&dropped_events, 1, __ATOMIC_RELAXED);
        if (failure != EAGAIN && failure != EWOULDBLOCK && failure != ENOBUFS) fallback(severity, code, message);
        return -1;
    }
    if (pending) __atomic_sub_fetch(&dropped_events, pending, __ATOMIC_RELAXED);
    return 0;
}
