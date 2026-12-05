#ifndef OPENWAVE_LOGGER_QUERY_H
#define OPENWAVE_LOGGER_QUERY_H

#include "record.h"

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define OW_FORMAT_MAX 8192

typedef struct {
    const char *source;
    const char *code;
    const char *app;
    const char *launch;
    const char *boot;
    char current_boot[40];
    int severity;
} OwFilter;

typedef struct {
    int json;
    int relative;
    int64_t origin;
} OwFormat;

typedef struct {
    unsigned long damaged;
    unsigned long matched;
} OwQueryStats;

typedef struct {
    char path[4096];
    ino_t inode;
    off_t position;
    char *line;
    size_t capacity;
} OwFollow;

typedef void (*OwEmit)(void *context, const char *text, size_t length);

void ow_boot_id(char *out, size_t size);
size_t ow_log_files(const char *directory, char ***names);
void ow_log_files_free(char **names, size_t count);
int ow_filter_matches(const OwFilter *filter, const OwRecord *record);
size_t ow_format_record(OwFormat *format, const char *line, const OwRecord *record, char *out, size_t size);
int ow_query_history(const char *directory, const OwFilter *filter, long last, OwFormat *format,
                     OwEmit emit, void *context, OwQueryStats *stats, OwFollow *follow);
int ow_follow_poll(OwFollow *follow, const OwFilter *filter, OwFormat *format,
                   OwEmit emit, void *context, OwQueryStats *stats);
void ow_follow_close(OwFollow *follow);

#endif
