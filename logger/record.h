#ifndef OPENWAVE_LOGGER_RECORD_H
#define OPENWAVE_LOGGER_RECORD_H

#include <stddef.h>
#include <stdint.h>

#define OW_UNSET INT64_MIN

typedef struct {
    int64_t version;
    char boot[40];
    uint64_t seq;
    int64_t mono_us;
    char wall[40];
    char source[64];
    int64_t pid;
    int64_t uid;
    char context[256];
    int severity;
    char code[65];
    char launch[65];
    char app[257];
    char user[65];
    char stage[65];
    char status[65];
    int64_t duration_us;
    int64_t process;
    int64_t producer_mono_us;
    int64_t producer_dropped;
    int64_t rate_dropped;
    int64_t storage_lost;
    char message[1025];
} OwRecord;

void ow_record_init(OwRecord *record);
int ow_record_from_datagram(const char *data, size_t length, OwRecord *record);
size_t ow_record_format(const OwRecord *record, char *out, size_t size);
int ow_record_parse(const char *line, OwRecord *record);
const char *ow_severity_name(int severity);
int ow_severity_from_name(const char *name);
void ow_redact(char *text, size_t size);

#endif
