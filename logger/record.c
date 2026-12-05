#define _GNU_SOURCE
#include "record.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static const char *const severity_names[] = {"debug", "info", "notice", "warning", "error", "critical"};

static const struct { const char *word; int rest; } secret_words[] = {
    {"password", 0}, {"passwd", 0}, {"passphrase", 0}, {"secret", 0}, {"token", 0}, {"authorization", 1},
    {"bearer", 0}, {"cookie", 1}, {"apikey", 0}, {"api_key", 0}, {"api-key", 0}, {"private_key", 0},
    {"privatekey", 0}, {"session_key", 0}, {"credential", 0},
};

const char *ow_severity_name(int severity)
{
    return severity >= 0 && severity <= 5 ? severity_names[severity] : "info";
}

int ow_severity_from_name(const char *name)
{
    for (int i = 0; i <= 5; ++i)
        if (!strcasecmp(name, severity_names[i])) return i;
    if (name[0] >= '0' && name[0] <= '5' && !name[1]) return name[0] - '0';
    return -1;
}

void ow_record_init(OwRecord *record)
{
    memset(record, 0, sizeof *record);
    record->severity = 1;
    record->pid = OW_UNSET;
    record->uid = OW_UNSET;
    record->duration_us = OW_UNSET;
    record->process = OW_UNSET;
    record->producer_mono_us = OW_UNSET;
    record->producer_dropped = OW_UNSET;
    record->rate_dropped = OW_UNSET;
    record->storage_lost = OW_UNSET;
}

static int word_start(const char *text, size_t at)
{
    return at == 0 || !(isalnum((unsigned char)text[at - 1]) || text[at - 1] == '_');
}

void ow_redact(char *text, size_t size)
{
    char out[2048];
    size_t used = 0, length = strlen(text);
    size_t i = 0;
    while (i < length && used + 1 < sizeof out) {
        size_t matched = 0;
        int rest = 0;
        if (word_start(text, i)) {
            for (size_t w = 0; w < sizeof secret_words / sizeof *secret_words; ++w) {
                size_t n = strlen(secret_words[w].word);
                if (!strncasecmp(text + i, secret_words[w].word, n)) { matched = n; rest = secret_words[w].rest; break; }
            }
        }
        if (!matched) { out[used++] = text[i++]; continue; }
        size_t j = i + matched;
        while (j < length && (isalnum((unsigned char)text[j]) || text[j] == '_' || text[j] == '-')) j++;
        size_t separator = j;
        while (separator < length && (text[separator] == ' ' || text[separator] == '=' || text[separator] == ':'
                                      || text[separator] == '"' || text[separator] == '\'')) separator++;
        int has_separator = separator > j && (memchr(text + j, '=', separator - j) || memchr(text + j, ':', separator - j)
                                              || !strncasecmp(text + i, "bearer", 6));
        size_t value = separator;
        if (rest) value = length;
        while (value < length && !isspace((unsigned char)text[value]) && text[value] != ',' && text[value] != ';'
               && text[value] != '&' && text[value] != '"' && text[value] != '\'') value++;
        if (!has_separator || value == separator) {
            for (size_t k = i; k < j && used + 1 < sizeof out; ++k) out[used++] = text[k];
            i = j;
            continue;
        }
        for (size_t k = i; k < separator && used + 1 < sizeof out; ++k) out[used++] = text[k];
        const char *mask = "[redacted]";
        for (size_t k = 0; mask[k] && used + 1 < sizeof out; ++k) out[used++] = mask[k];
        i = value;
    }
    out[used] = 0;
    snprintf(text, size, "%s", out);
}

static void copy_clean(char *out, size_t size, const char *value, size_t length)
{
    size_t used = 0;
    for (size_t i = 0; i < length && used + 1 < size; ++i) {
        unsigned char c = (unsigned char)value[i];
        out[used++] = c < 0x20 || c == 0x7f ? ' ' : (char)c;
    }
    while (used && (out[used - 1] & 0xC0) == 0x80) used--;
    if (used && (unsigned char)out[used - 1] >= 0xC0) used--;
    out[used] = 0;
}

static int valid_code(const char *code)
{
    size_t length = strlen(code);
    if (!length || length > 64) return 0;
    for (size_t i = 0; i < length; ++i) {
        char c = code[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) return 0;
    }
    return 1;
}

static int valid_token(const char *value)
{
    for (const char *p = value; *p; ++p) {
        char c = *p;
        if (!(isalnum((unsigned char)c) || c == '.' || c == '_' || c == '-' || c == ':' || c == '@')) return 0;
    }
    return 1;
}

static int parse_integer(const char *text, int64_t *out)
{
    char *end;
    errno = 0;
    long long value = strtoll(text, &end, 10);
    if (errno || end == text || *end) return 0;
    *out = value;
    return 1;
}

int ow_record_from_datagram(const char *data, size_t length, OwRecord *record)
{
    const char *end = data + length;
    const char *line = data;
    while (line < end) {
        const char *stop = memchr(line, '\n', (size_t)(end - line));
        if (!stop) stop = end;
        const char *equals = memchr(line, '=', (size_t)(stop - line));
        if (equals) {
            char key[33];
            size_t key_length = (size_t)(equals - line);
            const char *value = equals + 1;
            size_t value_length = (size_t)(stop - value);
            if (key_length && key_length < sizeof key) {
                memcpy(key, line, key_length);
                key[key_length] = 0;
                char number[32];
                if (!strcmp(key, "CODE")) copy_clean(record->code, sizeof record->code, value, value_length);
                else if (!strcmp(key, "MESSAGE")) copy_clean(record->message, sizeof record->message, value, value_length);
                else if (!strcmp(key, "LAUNCH")) copy_clean(record->launch, sizeof record->launch, value, value_length);
                else if (!strcmp(key, "APP")) copy_clean(record->app, sizeof record->app, value, value_length);
                else if (!strcmp(key, "USER")) copy_clean(record->user, sizeof record->user, value, value_length);
                else if (!strcmp(key, "STAGE")) copy_clean(record->stage, sizeof record->stage, value, value_length);
                else if (!strcmp(key, "STATUS")) copy_clean(record->status, sizeof record->status, value, value_length);
                else if (value_length < sizeof number) {
                    memcpy(number, value, value_length);
                    number[value_length] = 0;
                    int64_t parsed;
                    if (!strcmp(key, "SEVERITY")) {
                        int severity = ow_severity_from_name(number);
                        if (severity >= 0) record->severity = severity;
                    } else if (parse_integer(number, &parsed)) {
                        if (!strcmp(key, "MONO") && parsed >= 0) record->producer_mono_us = parsed;
                        else if (!strcmp(key, "DURATION_US") && parsed >= 0) record->duration_us = parsed;
                        else if (!strcmp(key, "PROCESS") && parsed > 0) record->process = parsed;
                        else if (!strcmp(key, "DROPPED") && parsed > 0) record->producer_dropped = parsed;
                    }
                }
            }
        }
        line = stop + 1;
    }
    if (!valid_code(record->code)) return 0;
    if (record->launch[0] && !valid_token(record->launch)) record->launch[0] = 0;
    if (record->user[0] && !valid_token(record->user)) record->user[0] = 0;
    if (record->stage[0] && !valid_token(record->stage)) record->stage[0] = 0;
    if (record->status[0] && !valid_token(record->status)) record->status[0] = 0;
    if (record->app[0] && !valid_token(record->app)) record->app[0] = 0;
    ow_redact(record->message, sizeof record->message);
    return 1;
}

typedef struct {
    char *out;
    size_t size;
    size_t used;
    int overflow;
} Writer;

static void put(Writer *w, const char *text, size_t length)
{
    if (w->used + length + 1 > w->size) { w->overflow = 1; return; }
    memcpy(w->out + w->used, text, length);
    w->used += length;
}

static void put_text(Writer *w, const char *text)
{
    put(w, text, strlen(text));
}

static size_t utf8_sequence(const unsigned char *s)
{
    if (s[0] < 0x80) return 1;
    size_t n = s[0] >= 0xF0 && s[0] <= 0xF4 ? 4 : s[0] >= 0xE0 ? 3 : s[0] >= 0xC2 && s[0] < 0xE0 ? 2 : 0;
    for (size_t i = 1; i < n; ++i) if ((s[i] & 0xC0) != 0x80) return 0;
    return n;
}

static void put_string(Writer *w, const char *key, const char *value)
{
    char escape[8];
    put_text(w, ",\"");
    put_text(w, key);
    put_text(w, "\":\"");
    const unsigned char *p = (const unsigned char *)value;
    while (*p) {
        if (*p == '"' || *p == '\\') { escape[0] = '\\'; escape[1] = (char)*p; put(w, escape, 2); p++; continue; }
        if (*p < 0x20 || *p == 0x7f) { snprintf(escape, sizeof escape, "\\u%04x", *p); put_text(w, escape); p++; continue; }
        size_t n = utf8_sequence(p);
        if (!n) { put_text(w, "?"); p++; continue; }
        put(w, (const char *)p, n);
        p += n;
    }
    put_text(w, "\"");
}

static void put_optional_string(Writer *w, const char *key, const char *value)
{
    if (value[0]) put_string(w, key, value);
}

static void put_number(Writer *w, const char *key, int64_t value)
{
    char text[96];
    snprintf(text, sizeof text, ",\"%s\":%lld", key, (long long)value);
    put_text(w, text);
}

static void put_optional_number(Writer *w, const char *key, int64_t value)
{
    if (value != OW_UNSET) put_number(w, key, value);
}

size_t ow_record_format(const OwRecord *record, char *out, size_t size)
{
    Writer w = {out, size, 0, 0};
    char head[64];
    snprintf(head, sizeof head, "{\"v\":%lld", (long long)record->version);
    put_text(&w, head);
    put_string(&w, "boot", record->boot);
    put_number(&w, "seq", (int64_t)record->seq);
    put_number(&w, "mono_us", record->mono_us);
    put_string(&w, "wall", record->wall);
    put_string(&w, "source", record->source);
    put_optional_number(&w, "pid", record->pid);
    put_optional_number(&w, "uid", record->uid);
    put_optional_string(&w, "context", record->context);
    put_string(&w, "severity", ow_severity_name(record->severity));
    put_string(&w, "code", record->code);
    put_optional_string(&w, "launch", record->launch);
    put_optional_string(&w, "app", record->app);
    put_optional_string(&w, "user", record->user);
    put_optional_string(&w, "stage", record->stage);
    put_optional_string(&w, "status", record->status);
    put_optional_number(&w, "duration_us", record->duration_us);
    put_optional_number(&w, "process", record->process);
    put_optional_number(&w, "producer_mono_us", record->producer_mono_us);
    put_optional_number(&w, "producer_dropped", record->producer_dropped);
    put_optional_number(&w, "rate_dropped", record->rate_dropped);
    put_optional_number(&w, "storage_lost", record->storage_lost);
    put_optional_string(&w, "message", record->message);
    put_text(&w, "}\n");
    if (w.overflow) return 0;
    out[w.used] = 0;
    return w.used;
}

static const char *skip_space(const char *p)
{
    while (*p == ' ' || *p == '\t') p++;
    return p;
}

static const char *parse_string(const char *p, char *out, size_t size)
{
    if (*p != '"') return NULL;
    p++;
    size_t used = 0;
    while (*p && *p != '"') {
        char c = *p++;
        if (c == '\\') {
            char e = *p++;
            if (e == 'u') {
                unsigned value;
                if (sscanf(p, "%4x", &value) != 1) return NULL;
                p += 4;
                c = value < 0x80 ? (char)value : '?';
            } else if (e == 'n') c = '\n';
            else if (e == 't') c = '\t';
            else if (e == 'r') c = '\r';
            else if (e == '"' || e == '\\' || e == '/') c = e;
            else return NULL;
        }
        if (used + 1 < size) out[used++] = c;
    }
    if (*p != '"') return NULL;
    if (size) out[used] = 0;
    return p + 1;
}

int ow_record_parse(const char *line, OwRecord *record)
{
    ow_record_init(record);
    record->version = 0;
    const char *p = skip_space(line);
    if (*p++ != '{') return 0;
    int fields = 0;
    for (;;) {
        p = skip_space(p);
        if (*p == '}') break;
        char key[32];
        p = parse_string(p, key, sizeof key);
        if (!p) return 0;
        p = skip_space(p);
        if (*p++ != ':') return 0;
        p = skip_space(p);
        if (*p == '"') {
            char value[1100];
            p = parse_string(p, value, sizeof value);
            if (!p) return 0;
            struct { const char *name; char *target; size_t size; } strings[] = {
                {"boot", record->boot, sizeof record->boot}, {"wall", record->wall, sizeof record->wall},
                {"source", record->source, sizeof record->source}, {"context", record->context, sizeof record->context},
                {"code", record->code, sizeof record->code}, {"launch", record->launch, sizeof record->launch},
                {"app", record->app, sizeof record->app}, {"user", record->user, sizeof record->user},
                {"stage", record->stage, sizeof record->stage}, {"status", record->status, sizeof record->status},
                {"message", record->message, sizeof record->message},
            };
            if (!strcmp(key, "severity")) {
                int severity = ow_severity_from_name(value);
                record->severity = severity < 0 ? 1 : severity;
            }
            for (size_t i = 0; i < sizeof strings / sizeof *strings; ++i)
                if (!strcmp(key, strings[i].name)) snprintf(strings[i].target, strings[i].size, "%s", value);
        } else {
            char *end;
            errno = 0;
            long long value = strtoll(p, &end, 10);
            if (end == p || errno) return 0;
            p = end;
            struct { const char *name; int64_t *target; } numbers[] = {
                {"v", &record->version}, {"mono_us", &record->mono_us}, {"pid", &record->pid}, {"uid", &record->uid},
                {"duration_us", &record->duration_us}, {"process", &record->process},
                {"producer_mono_us", &record->producer_mono_us}, {"producer_dropped", &record->producer_dropped},
                {"rate_dropped", &record->rate_dropped}, {"storage_lost", &record->storage_lost},
            };
            if (!strcmp(key, "seq")) record->seq = (uint64_t)value;
            for (size_t i = 0; i < sizeof numbers / sizeof *numbers; ++i)
                if (!strcmp(key, numbers[i].name)) *numbers[i].target = value;
        }
        fields++;
        p = skip_space(p);
        if (*p == ',') { p++; continue; }
        if (*p == '}') break;
        return 0;
    }
    return fields > 0 && record->version > 0 && record->code[0];
}
