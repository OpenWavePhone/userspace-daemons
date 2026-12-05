#define _GNU_SOURCE
#include "query.h"

#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    char *line;
    OwRecord record;
} Entry;

void ow_boot_id(char *out, size_t size)
{
    snprintf(out, size, "unknown");
    FILE *file = fopen("/proc/sys/kernel/random/boot_id", "re");
    if (!file) return;
    if (fgets(out, (int)size, file)) out[strcspn(out, "\n")] = 0;
    fclose(file);
}

static int compare_names(const void *left, const void *right)
{
    return strcmp(*(char *const *)left, *(char *const *)right);
}

size_t ow_log_files(const char *directory, char ***out)
{
    *out = NULL;
    DIR *dir = opendir(directory);
    if (!dir) return 0;
    size_t count = 0, capacity = 0;
    char **names = NULL;
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        if (strncmp(entry->d_name, "segment-", 8) || !strstr(entry->d_name, ".jsonl")) continue;
        if (count + 2 > capacity) {
            capacity = capacity ? capacity * 2 : 16;
            char **grown = realloc(names, capacity * sizeof *names);
            if (!grown) break;
            names = grown;
        }
        names[count++] = strdup(entry->d_name);
    }
    closedir(dir);
    if (count) qsort(names, count, sizeof *names, compare_names);
    if (count + 1 > capacity) {
        char **grown = realloc(names, (count + 1) * sizeof *names);
        if (!grown) { *out = names; return count; }
        names = grown;
    }
    names[count++] = strdup("current.jsonl");
    *out = names;
    return count;
}

void ow_log_files_free(char **names, size_t count)
{
    for (size_t i = 0; i < count; ++i) free(names[i]);
    free(names);
}

int ow_filter_matches(const OwFilter *f, const OwRecord *r)
{
    if (f->boot && strcmp(f->boot, "all") && strcmp(r->boot, !strcmp(f->boot, "current") ? f->current_boot : f->boot)) return 0;
    if (f->source && strcmp(r->source, f->source)) return 0;
    if (f->code && strncmp(r->code, f->code, strlen(f->code))) return 0;
    if (f->app && strcmp(r->app, f->app)) return 0;
    if (f->launch && strncmp(r->launch, f->launch, strlen(f->launch))) return 0;
    if (r->severity < f->severity) return 0;
    return 1;
}

static void put(char *out, size_t size, size_t *used, const char *format, ...)
{
    if (*used >= size) return;
    va_list args;
    va_start(args, format);
    int n = vsnprintf(out + *used, size - *used, format, args);
    va_end(args);
    if (n < 0) return;
    *used = (size_t)n >= size - *used ? size - 1 : *used + (size_t)n;
}

size_t ow_format_record(OwFormat *o, const char *line, const OwRecord *r, char *out, size_t size)
{
    size_t used = 0;
    if (!size) return 0;
    out[0] = 0;
    if (o->json) {
        size_t length = strlen(line);
        if (length && line[length - 1] == '\n') length--;
        if (length > size - 2) length = size - 2;
        memcpy(out, line, length);
        out[length] = '\n';
        out[length + 1] = 0;
        return length + 1;
    }
    if (o->relative) {
        if (o->origin == OW_UNSET) o->origin = r->mono_us;
        put(out, size, &used, "+%9.1f ms ", (double)(r->mono_us - o->origin) / 1000.0);
    } else {
        put(out, size, &used, "%s ", r->wall[0] ? r->wall : "-");
    }
    put(out, size, &used, "%-8s %-14s %-24s", ow_severity_name(r->severity), r->source, r->code);
    if (r->launch[0] && !o->relative) put(out, size, &used, " launch=%.8s", r->launch);
    if (r->app[0]) put(out, size, &used, " app=%s", r->app);
    if (r->stage[0]) put(out, size, &used, " stage=%s", r->stage);
    if (r->status[0]) put(out, size, &used, " status=%s", r->status);
    if (r->process != OW_UNSET) put(out, size, &used, " process=%lld", (long long)r->process);
    if (r->duration_us != OW_UNSET) put(out, size, &used, " took=%.1fms", (double)r->duration_us / 1000.0);
    if (r->producer_dropped != OW_UNSET) put(out, size, &used, " producer_dropped=%lld", (long long)r->producer_dropped);
    if (r->rate_dropped != OW_UNSET) put(out, size, &used, " rate_dropped=%lld", (long long)r->rate_dropped);
    if (r->storage_lost != OW_UNSET) put(out, size, &used, " storage_lost=%lld", (long long)r->storage_lost);
    if (r->message[0]) put(out, size, &used, "  %s", r->message);
    if (used >= size - 1) used = size - 2;
    out[used++] = '\n';
    out[used] = 0;
    return used;
}

static void deliver(OwFormat *format, const char *line, const OwRecord *record, OwEmit emit, void *context)
{
    char text[OW_FORMAT_MAX];
    size_t length = ow_format_record(format, line, record, text, sizeof text);
    emit(context, text, length);
}

static void consume(const OwFilter *filter, OwFormat *format, OwEmit emit, void *context, OwQueryStats *stats,
                    Entry *ring, long last, long *ring_count, long *ring_next, const char *line)
{
    OwRecord record;
    if (!ow_record_parse(line, &record)) {
        if (strspn(line, " \t\r\n") != strlen(line)) stats->damaged++;
        return;
    }
    if (!ow_filter_matches(filter, &record)) return;
    stats->matched++;
    if (last <= 0) { deliver(format, line, &record, emit, context); return; }
    Entry *slot = &ring[*ring_next];
    free(slot->line);
    slot->line = strdup(line);
    slot->record = record;
    *ring_next = (*ring_next + 1) % last;
    if (*ring_count < last) (*ring_count)++;
}

int ow_query_history(const char *directory, const OwFilter *filter, long last, OwFormat *format,
                     OwEmit emit, void *context, OwQueryStats *stats, OwFollow *follow)
{
    if (access(directory, R_OK | X_OK)) return -1;
    char **names;
    size_t count = ow_log_files(directory, &names);
    Entry *ring = last > 0 ? calloc((size_t)last, sizeof *ring) : NULL;
    if (last > 0 && !ring) { ow_log_files_free(names, count); errno = ENOMEM; return -1; }
    long ring_count = 0, ring_next = 0;
    char *line = NULL;
    size_t capacity = 0;
    if (follow) {
        memset(follow, 0, sizeof *follow);
        snprintf(follow->path, sizeof follow->path, "%s/current.jsonl", directory);
    }
    for (size_t i = 0; i < count; ++i) {
        char path[4096];
        snprintf(path, sizeof path, "%s/%s", directory, names[i]);
        FILE *file = fopen(path, "re");
        if (!file) continue;
        while (getline(&line, &capacity, file) > 0) {
            if (line[strlen(line) - 1] != '\n' && i + 1 == count) break;
            consume(filter, format, emit, context, stats, ring, last, &ring_count, &ring_next, line);
        }
        if (i + 1 == count && follow) {
            struct stat st;
            if (!fstat(fileno(file), &st)) follow->inode = st.st_ino;
            follow->position = ftello(file);
        }
        fclose(file);
    }
    for (long k = 0; k < ring_count; ++k) {
        Entry *entry = &ring[(ring_next - ring_count + k + last) % last];
        deliver(format, entry->line, &entry->record, emit, context);
    }
    for (long k = 0; ring && k < last; ++k) free(ring[k].line);
    free(ring);
    free(line);
    ow_log_files_free(names, count);
    return 0;
}

int ow_follow_poll(OwFollow *follow, const OwFilter *filter, OwFormat *format,
                   OwEmit emit, void *context, OwQueryStats *stats)
{
    struct stat st;
    if (stat(follow->path, &st)) return 0;
    if (st.st_ino != follow->inode) { follow->inode = st.st_ino; follow->position = 0; }
    if (st.st_size < follow->position) follow->position = 0;
    if (st.st_size == follow->position) return 0;
    FILE *file = fopen(follow->path, "re");
    if (!file) return 0;
    int delivered = 0;
    if (!fseeko(file, follow->position, SEEK_SET)) {
        ssize_t got;
        while ((got = getline(&follow->line, &follow->capacity, file)) > 0 && follow->line[got - 1] == '\n') {
            unsigned long before = stats->matched;
            consume(filter, format, emit, context, stats, NULL, 0, NULL, NULL, follow->line);
            delivered += stats->matched != before;
            follow->position += got;
        }
    }
    fclose(file);
    return delivered;
}

void ow_follow_close(OwFollow *follow)
{
    free(follow->line);
    follow->line = NULL;
    follow->capacity = 0;
}
