#ifndef OPENWAVE_LOGGER_H
#define OPENWAVE_LOGGER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OPENWAVE_LOGGER_SOCKET "/run/openwave/logger/socket"
#define OPENWAVE_LOGGER_DIRECTORY "/var/log/openwave"
#define OPENWAVE_LOGGER_SCHEMA 1
#define OPENWAVE_LOGGER_DATAGRAM_MAX 4096

enum openwave_log_severity {
    OPENWAVE_LOG_DEBUG = 0,
    OPENWAVE_LOG_INFO = 1,
    OPENWAVE_LOG_NOTICE = 2,
    OPENWAVE_LOG_WARNING = 3,
    OPENWAVE_LOG_ERROR = 4,
    OPENWAVE_LOG_CRITICAL = 5
};

int openwave_log(enum openwave_log_severity severity, const char *code, const char *message, ...)
    __attribute__((sentinel));
uint64_t openwave_log_dropped(void);
int64_t openwave_log_monotonic_us(void);

#ifdef __cplusplus
}
#endif

#endif
