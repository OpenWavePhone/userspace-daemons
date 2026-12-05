#define _GNU_SOURCE
#include "openwave/logger.h"
#include "query.h"

#include <dbus/dbus.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define PORT_NAME "org.openwave.diagnostics"
#define BUS_ADDRESS "unix:path=/run/dbus/system_bus_socket"
#define APPD_NAME "org.openwave.Applications"
#define APPD_PATH "/org/openwave/Applications"
#define APPD_INTERFACE "org.openwave.Applications1"
#define CALL_TIMEOUT_MS 5000
#define INPUT_MAX 256
#define TOKENS_MAX 12
#define VALUE_MAX 64
#define OUTPUT_CAPACITY (1024 * 1024)
#define SHOW_DEFAULT 50
#define SHOW_MAX 1000
#define FOLLOW_RATE 100.0
#define FOLLOW_BURST 200.0
#define COMMAND_RATE 5.0
#define COMMAND_BURST 10.0
#define FOLLOW_INTERVAL_MS 250
#define RESCAN_MS 5000
#define IDLE_MS 500

typedef struct {
    double tokens;
    double rate;
    double burst;
    int64_t refilled;
} Bucket;

typedef struct {
    const char *directory;
    const char *device;
    const char *sysfs;
    const char *port_name;
    const char *bus_address;
    int fd;
    int tty;
    int connected;
    int waiting_reported;
    char input[INPUT_MAX + 1];
    size_t input_length;
    int overlong;
    int telnet;
    int escape;
    int after_cr;
    char *output;
    size_t head;
    size_t length;
    unsigned long dropped_lines;
    int following;
    OwFollow follow;
    OwFilter filter;
    OwFormat format;
    char values[6][VALUE_MAX + 1];
    unsigned long rate_skipped;
    int64_t follow_due;
    int64_t notice_due;
    Bucket follow_bucket;
    Bucket command_bucket;
    int limit_emit;
} Bridge;

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int take(Bucket *bucket)
{
    int64_t now = now_ms();
    bucket->tokens += (double)(now - bucket->refilled) * bucket->rate / 1000.0;
    if (bucket->tokens > bucket->burst) bucket->tokens = bucket->burst;
    bucket->refilled = now;
    if (bucket->tokens < 1.0) return 0;
    bucket->tokens -= 1.0;
    return 1;
}

static size_t space(Bridge *b)
{
    return OUTPUT_CAPACITY - b->length;
}

static void push(Bridge *b, const char *data, size_t size)
{
    for (size_t i = 0; i < size; ++i) {
        b->output[(b->head + b->length) % OUTPUT_CAPACITY] = data[i];
        b->length++;
    }
}

static int queue(Bridge *b, const char *text, size_t size)
{
    size_t needed = size;
    for (size_t i = 0; i < size; ++i) needed += text[i] == '\n';
    if (needed > space(b)) return 0;
    for (size_t i = 0; i < size; ++i) {
        char c = text[i];
        if (c == '\n') push(b, "\r\n", 2);
        else if ((unsigned char)c == 0xff) push(b, "?", 1);
        else push(b, &c, 1);
    }
    return 1;
}

static void say(Bridge *b, const char *format, ...)
{
    char text[1024];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(text, sizeof text, format, args);
    va_end(args);
    if (n < 0) return;
    if ((size_t)n >= sizeof text) n = sizeof text - 1;
    if (!queue(b, text, (size_t)n)) b->dropped_lines++;
}

static void notices(Bridge *b)
{
    if (b->dropped_lines && space(b) > 256) {
        unsigned long count = b->dropped_lines;
        b->dropped_lines = 0;
        say(b, "[diagbridge: %lu line%s dropped because the client is reading too slowly]\n", count, count == 1 ? "" : "s");
    }
    if (b->rate_skipped && now_ms() >= b->notice_due) {
        unsigned long count = b->rate_skipped;
        b->rate_skipped = 0;
        b->notice_due = now_ms() + 1000;
        say(b, "[diagbridge: %lu record%s skipped by the %.0f/s rate limit]\n", count, count == 1 ? "" : "s", FOLLOW_RATE);
    }
}

static void emit(void *context, const char *text, size_t size)
{
    Bridge *b = context;
    if (b->limit_emit && !take(&b->follow_bucket)) { b->rate_skipped++; return; }
    if (!queue(b, text, size)) b->dropped_lines++;
}

static void prompt(Bridge *b)
{
    say(b, "logger> ");
}

static void flush(Bridge *b)
{
    while (b->length && b->fd >= 0) {
        size_t chunk = b->length;
        if (b->head + chunk > OUTPUT_CAPACITY) chunk = OUTPUT_CAPACITY - b->head;
        ssize_t written = write(b->fd, b->output + b->head, chunk);
        if (written <= 0) return;
        b->head = (b->head + (size_t)written) % OUTPUT_CAPACITY;
        b->length -= (size_t)written;
    }
    if (!b->length) b->head = 0;
}

static void stop_following(Bridge *b)
{
    if (!b->following) return;
    b->following = 0;
    ow_follow_close(&b->follow);
}

static void reset_session(Bridge *b)
{
    stop_following(b);
    b->input_length = 0;
    b->overlong = 0;
    b->telnet = 0;
    b->escape = 0;
    b->after_cr = 0;
    b->head = b->length = 0;
    b->dropped_lines = 0;
    b->rate_skipped = 0;
    b->follow_bucket = (Bucket){FOLLOW_BURST, FOLLOW_RATE, FOLLOW_BURST, now_ms()};
    b->command_bucket = (Bucket){COMMAND_BURST, COMMAND_RATE, COMMAND_BURST, now_ms()};
}

static void banner(Bridge *b)
{
    say(b, "\nOpenWave diagnostic bridge: Logger history and application start/stop.\n"
           "Boot %s. Type \"help\" for commands.\n", b->filter.current_boot);
    prompt(b);
}

static void help(Bridge *b)
{
    say(b, "Commands:\n"
           "  show [N] [FILTER...] [json]   last N records of this boot (default %d, at most %d)\n"
           "  follow [FILTER...] [json]     stream new records; Enter, q or Ctrl-C stops\n"
           "  launch ID [json]              one launch, times relative to its first event\n"
           "  status                        stored segments and sizes\n"
           "  apps                          installed applications and running processes\n"
           "  start APP                     ask appd to launch an application\n"
           "  stop APP                      ask appd to terminate an application\n"
           "  help                          this list\n"
           "  quit                          end the session\n"
           "Filters:\n"
           "  source=NAME  code=PREFIX  app=ID  launch=PREFIX  severity=LEVEL  boot=current|all|ID\n"
           "  Levels: debug info notice warning error critical\n",
           SHOW_DEFAULT, SHOW_MAX);
}

static int token_value(const char *value)
{
    size_t n = strlen(value);
    if (!n || n > VALUE_MAX) return 0;
    for (size_t i = 0; i < n; ++i) {
        char c = value[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-' || c == ':'))
            return 0;
    }
    return 1;
}

static int parse_filters(Bridge *b, char **tokens, int count, int first, long *last, int allow_count)
{
    static const char *keys[] = {"source", "code", "app", "launch", "severity", "boot"};
    char boot[40];
    memcpy(boot, b->filter.current_boot, sizeof boot);
    memset(&b->filter, 0, sizeof b->filter);
    memcpy(b->filter.current_boot, boot, sizeof boot);
    b->filter.boot = "current";
    b->format = (OwFormat){.origin = OW_UNSET};
    for (int i = first; i < count; ++i) {
        char *token = tokens[i];
        if (!strcmp(token, "json")) { b->format.json = 1; continue; }
        if (allow_count && last && token[0] >= '0' && token[0] <= '9') {
            char *end;
            long value = strtol(token, &end, 10);
            if (*end || value <= 0 || value > SHOW_MAX) { say(b, "error: N must be between 1 and %d\n", SHOW_MAX); return 0; }
            *last = value;
            continue;
        }
        char *equals = strchr(token, '=');
        if (!equals) { say(b, "error: expected KEY=VALUE, got \"%.40s\"\n", token); return 0; }
        *equals = 0;
        const char *value = equals + 1;
        int key = -1;
        for (int k = 0; k < 6; ++k) if (!strcmp(token, keys[k])) key = k;
        if (key < 0) { say(b, "error: unknown filter \"%.40s\"\n", token); return 0; }
        if (!token_value(value)) { say(b, "error: %s needs a value of letters, digits, . _ - or : (at most %d)\n", keys[key], VALUE_MAX); return 0; }
        snprintf(b->values[key], sizeof b->values[key], "%s", value);
        switch (key) {
        case 0: b->filter.source = b->values[0]; break;
        case 1: b->filter.code = b->values[1]; break;
        case 2: b->filter.app = b->values[2]; break;
        case 3: b->filter.launch = b->values[3]; break;
        case 4:
            b->filter.severity = ow_severity_from_name(value);
            if (b->filter.severity < 0) { say(b, "error: unknown severity \"%s\"\n", value); return 0; }
            break;
        case 5: b->filter.boot = b->values[5]; break;
        }
    }
    return 1;
}

static void history(Bridge *b, long last)
{
    OwQueryStats stats = {0};
    b->limit_emit = 0;
    if (ow_query_history(b->directory, &b->filter, last, &b->format, emit, b, &stats, NULL)) {
        say(b, "error: cannot read the Logger store: %s\n", strerror(errno));
        return;
    }
    if (!stats.matched) say(b, "(no matching records)\n");
    if (stats.damaged) say(b, "(skipped %lu damaged line%s)\n", stats.damaged, stats.damaged == 1 ? "" : "s");
}

static void status(Bridge *b)
{
    char **names;
    size_t count = ow_log_files(b->directory, &names);
    unsigned long long total = 0;
    say(b, "directory: %s\nboot:      %s\n", b->directory, b->filter.current_boot);
    for (size_t i = 0; i < count; ++i) {
        char path[4096];
        struct stat st;
        snprintf(path, sizeof path, "%s/%s", b->directory, names[i]);
        if (!stat(path, &st)) {
            total += (unsigned long long)st.st_size;
            say(b, "  %-32s %10lld bytes\n", names[i], (long long)st.st_size);
        } else {
            say(b, "  %-32s unreadable: %s\n", names[i], strerror(errno));
        }
    }
    ow_log_files_free(names, count);
    say(b, "stored:    %llu bytes\nlimits:    show at most %d records, follow %.0f records/s\n", total, SHOW_MAX, FOLLOW_RATE);
}

static DBusMessage *appd_call(Bridge *b, const char *member, const char *app)
{
    DBusError error;
    dbus_error_init(&error);
    DBusConnection *bus = dbus_connection_open_private(b->bus_address, &error);
    if (bus) {
        dbus_connection_set_exit_on_disconnect(bus, FALSE);
        if (!dbus_bus_register(bus, &error)) { dbus_connection_close(bus); dbus_connection_unref(bus); bus = NULL; }
    }
    if (!bus) {
        say(b, "error: cannot reach appd: %s\n", error.message ? error.message : "no system bus");
        dbus_error_free(&error);
        return NULL;
    }
    DBusMessage *call = dbus_message_new_method_call(APPD_NAME, APPD_PATH, APPD_INTERFACE, member);
    DBusMessage *reply = NULL;
    if (call) {
        DBusMessageIter arguments, list;
        dbus_message_iter_init_append(call, &arguments);
        int okay = 1;
        if (app) okay = dbus_message_iter_append_basic(&arguments, DBUS_TYPE_STRING, &app);
        if (okay && !strcmp(member, "Launch")) {
            okay = dbus_message_iter_open_container(&arguments, DBUS_TYPE_ARRAY, DBUS_TYPE_STRING_AS_STRING, &list)
                && dbus_message_iter_close_container(&arguments, &list);
        }
        if (okay) reply = dbus_connection_send_with_reply_and_block(bus, call, CALL_TIMEOUT_MS, &error);
        dbus_message_unref(call);
    }
    if (!reply) say(b, "error: appd refused: %s\n", error.message ? error.message : "no reply");
    dbus_error_free(&error);
    dbus_connection_close(bus);
    dbus_connection_unref(bus);
    return reply;
}

static int entry_value(DBusMessageIter *entry, const char *key, char *text, size_t size, dbus_uint32_t *number, dbus_bool_t *flag)
{
    DBusMessageIter pair, variant;
    const char *name;
    dbus_message_iter_recurse(entry, &pair);
    if (dbus_message_iter_get_arg_type(&pair) != DBUS_TYPE_STRING) return 0;
    dbus_message_iter_get_basic(&pair, &name);
    if (strcmp(name, key) || !dbus_message_iter_next(&pair)) return 0;
    dbus_message_iter_recurse(&pair, &variant);
    int type = dbus_message_iter_get_arg_type(&variant);
    if (text && type == DBUS_TYPE_STRING) { const char *value; dbus_message_iter_get_basic(&variant, &value); snprintf(text, size, "%s", value); return 1; }
    if (number && type == DBUS_TYPE_UINT32) { dbus_message_iter_get_basic(&variant, number); return 1; }
    if (flag && type == DBUS_TYPE_BOOLEAN) { dbus_message_iter_get_basic(&variant, flag); return 1; }
    return 0;
}

static void applications(Bridge *b)
{
    DBusMessage *reply = appd_call(b, "ListApplications", NULL);
    if (!reply) return;
    DBusMessageIter top, list, item, entry;
    unsigned count = 0;
    if (dbus_message_iter_init(reply, &top) && dbus_message_iter_get_arg_type(&top) == DBUS_TYPE_ARRAY) {
        say(b, "%-40s %-8s %s\n", "APP", "PID", "NAME");
        dbus_message_iter_recurse(&top, &list);
        while (dbus_message_iter_get_arg_type(&list) == DBUS_TYPE_ARRAY) {
            char id[257] = "", name[129] = "";
            dbus_uint32_t pid = 0;
            dbus_bool_t launchable = FALSE;
            dbus_message_iter_recurse(&list, &item);
            while (dbus_message_iter_get_arg_type(&item) == DBUS_TYPE_DICT_ENTRY) {
                entry = item;
                entry_value(&entry, "appId", id, sizeof id, NULL, NULL);
                entry_value(&entry, "name", name, sizeof name, NULL, NULL);
                entry_value(&entry, "pid", NULL, 0, &pid, NULL);
                entry_value(&entry, "launchable", NULL, 0, NULL, &launchable);
                dbus_message_iter_next(&item);
            }
            if (launchable && id[0]) {
                for (char *c = name; *c; ++c) if ((unsigned char)*c < 0x20) *c = ' ';
                if (pid) say(b, "%-40s %-8u %s\n", id, (unsigned)pid, name);
                else say(b, "%-40s %-8s %s\n", id, "-", name);
                count++;
            }
            dbus_message_iter_next(&list);
        }
    }
    if (!count) say(b, "(no launchable applications)\n");
    dbus_message_unref(reply);
}

static void control(Bridge *b, const char *command, const char *app)
{
    DBusMessage *reply = appd_call(b, !strcmp(command, "start") ? "Launch" : "Terminate", app);
    if (!reply) return;
    if (!strcmp(command, "start")) say(b, "start requested for %s; appd hands it to the compositor\n", app);
    else say(b, "stop requested for %s\n", app);
    dbus_message_unref(reply);
}

static int run_command(Bridge *b, char *line)
{
    char *tokens[TOKENS_MAX + 1];
    int count = 0;
    for (char *save = NULL, *token = strtok_r(line, " \t", &save); token; token = strtok_r(NULL, " \t", &save)) {
        if (count == TOKENS_MAX) { say(b, "error: too many arguments (at most %d)\n", TOKENS_MAX - 1); return 1; }
        tokens[count++] = token;
    }
    if (!count) return 1;
    if (!take(&b->command_bucket)) { say(b, "error: too many commands; wait a moment\n"); return 1; }
    const char *command = tokens[0];
    if (!strcmp(command, "help") || !strcmp(command, "?")) { if (count > 1) say(b, "error: help takes no arguments\n"); else help(b); return 1; }
    if (!strcmp(command, "quit") || !strcmp(command, "exit")) {
        reset_session(b);
        say(b, "Session ended. To leave telnet press Ctrl-] and type quit.\n");
        banner(b);
        return 0;
    }
    if (!strcmp(command, "status")) { if (count > 1) say(b, "error: status takes no arguments\n"); else status(b); return 1; }
    if (!strcmp(command, "apps")) { if (count > 1) say(b, "error: apps takes no arguments\n"); else applications(b); return 1; }
    if (!strcmp(command, "start") || !strcmp(command, "stop")) {
        if (count != 2 || !token_value(tokens[1])) { say(b, "error: usage: %s APP\n", command); return 1; }
        control(b, command, tokens[1]);
        return 1;
    }
    if (!strcmp(command, "show")) {
        long last = SHOW_DEFAULT;
        if (parse_filters(b, tokens, count, 1, &last, 1)) history(b, last);
        return 1;
    }
    if (!strcmp(command, "launch")) {
        if (count < 2 || !token_value(tokens[1])) { say(b, "error: usage: launch ID [json]\n"); return 1; }
        if (!parse_filters(b, tokens, count, 2, NULL, 0)) return 1;
        snprintf(b->values[3], sizeof b->values[3], "%s", tokens[1]);
        b->filter.launch = b->values[3];
        b->filter.boot = "all";
        b->format.relative = !b->format.json;
        history(b, SHOW_MAX);
        return 1;
    }
    if (!strcmp(command, "follow")) {
        if (!parse_filters(b, tokens, count, 1, NULL, 0)) return 1;
        OwQueryStats stats = {0};
        b->limit_emit = 0;
        if (ow_query_history(b->directory, &b->filter, 10, &b->format, emit, b, &stats, &b->follow)) {
            say(b, "error: cannot read the Logger store: %s\n", strerror(errno));
            return 1;
        }
        b->following = 1;
        b->follow_due = now_ms();
        b->follow_bucket = (Bucket){FOLLOW_BURST, FOLLOW_RATE, FOLLOW_BURST, now_ms()};
        say(b, "(following; press Enter, q or Ctrl-C to stop)\n");
        return 1;
    }
    say(b, "error: unknown command \"%.40s\"; type help\n", command);
    return 1;
}

static void submit(Bridge *b)
{
    say(b, "\n");
    int again = 1;
    if (b->overlong) {
        say(b, "error: line too long (at most %d characters)\n", INPUT_MAX);
    } else {
        b->input[b->input_length] = 0;
        again = run_command(b, b->input);
    }
    b->input_length = 0;
    b->overlong = 0;
    if (again && !b->following) prompt(b);
}

static void key(Bridge *b, unsigned char c)
{
    if (b->after_cr) {
        b->after_cr = 0;
        if (c == '\n' || c == 0) return;
    }
    if (b->escape == 1) { b->escape = c == '[' || c == 'O' ? 2 : 0; return; }
    if (b->escape == 2) { if (c >= 0x40 && c <= 0x7e) b->escape = 0; return; }
    if (c == 27) { b->escape = 1; return; }
    if (b->following) {
        if (c == 3 || c == '\r' || c == '\n' || c == 'q' || c == 'Q') {
            if (c == '\r') b->after_cr = 1;
            stop_following(b);
            say(b, "(stopped)\n");
            prompt(b);
        }
        return;
    }
    switch (c) {
    case '\r': b->after_cr = 1; submit(b); return;
    case '\n': submit(b); return;
    case 3: b->input_length = 0; b->overlong = 0; say(b, "^C\n"); prompt(b); return;
    case 4:
        if (!b->input_length) { snprintf(b->input, sizeof b->input, "quit"); b->input_length = 4; submit(b); }
        return;
    case 21:
        while (b->input_length) { say(b, "\b \b"); b->input_length--; }
        b->overlong = 0;
        return;
    case 8: case 127:
        if (b->input_length) { say(b, "\b \b"); b->input_length--; }
        return;
    }
    if (c < 0x20 || c > 0x7e) return;
    if (b->input_length >= INPUT_MAX) { b->overlong = 1; return; }
    b->input[b->input_length++] = (char)c;
    char echo = (char)c;
    if (!queue(b, &echo, 1)) b->dropped_lines++;
}

static void receive(Bridge *b, const unsigned char *data, size_t size)
{
    for (size_t i = 0; i < size; ++i) {
        unsigned char c = data[i];
        switch (b->telnet) {
        case 0: if (c == 255) b->telnet = 1; else key(b, c); break;
        case 1: b->telnet = c >= 251 && c <= 254 ? 2 : c == 250 ? 3 : 0; break;
        case 2: b->telnet = 0; break;
        case 3: if (c == 255) b->telnet = 4; break;
        case 4: b->telnet = c == 240 ? 0 : 3; break;
        }
    }
}

static int find_port(Bridge *b, char *path, size_t size)
{
    if (b->device) { snprintf(path, size, "%s", b->device); return 1; }
    DIR *dir = opendir(b->sysfs);
    if (!dir) return 0;
    struct dirent *entry;
    int found = 0;
    while (!found && (entry = readdir(dir))) {
        if (strncmp(entry->d_name, "vport", 5)) continue;
        char name_path[512], name[128] = "";
        snprintf(name_path, sizeof name_path, "%s/%s/name", b->sysfs, entry->d_name);
        FILE *file = fopen(name_path, "re");
        if (!file) continue;
        if (fgets(name, sizeof name, file)) name[strcspn(name, "\n")] = 0;
        fclose(file);
        if (!strcmp(name, b->port_name)) {
            snprintf(path, size, "/dev/%s", entry->d_name);
            found = 1;
        }
    }
    closedir(dir);
    return found;
}

static void open_port(Bridge *b)
{
    char path[512];
    if (!find_port(b, path, sizeof path)) {
        if (!b->waiting_reported) fprintf(stderr, "diagbridge: waiting for the %s port\n", b->port_name);
        b->waiting_reported = 1;
        return;
    }
    b->fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
    if (b->fd < 0) {
        if (!b->waiting_reported) fprintf(stderr, "diagbridge: cannot open %s: %s\n", path, strerror(errno));
        b->waiting_reported = 1;
        return;
    }
    b->waiting_reported = 0;
    b->tty = b->device && isatty(b->fd);
    if (b->tty) {
        struct termios mode;
        if (!tcgetattr(b->fd, &mode)) { cfmakeraw(&mode); tcsetattr(b->fd, TCSANOW, &mode); }
    }
    fprintf(stderr, "diagbridge: listening on %s\n", path);
}

static void close_port(Bridge *b)
{
    if (b->fd >= 0) close(b->fd);
    b->fd = -1;
    if (b->connected) fprintf(stderr, "diagbridge: client disconnected\n");
    b->connected = 0;
    reset_session(b);
}

static void disconnected(Bridge *b)
{
    if (!b->connected) return;
    b->connected = 0;
    reset_session(b);
    fprintf(stderr, "diagbridge: client disconnected\n");
}

static void usage(FILE *stream)
{
    fprintf(stream, "Usage: diagbridge [--directory DIR] [--port-name NAME] [--device PATH] [--sysfs DIR] [--bus ADDRESS]\n");
}

int main(int argc, char **argv)
{
    Bridge b = {.directory = OPENWAVE_LOGGER_DIRECTORY, .sysfs = "/sys/class/virtio-ports", .port_name = PORT_NAME, .bus_address = BUS_ADDRESS, .fd = -1};
    static const struct option options[] = {
        {"directory", required_argument, 0, 'd'}, {"port-name", required_argument, 0, 'p'},
        {"device", required_argument, 0, 'D'}, {"sysfs", required_argument, 0, 's'}, {"bus", required_argument, 0, 'B'},
        {"help", no_argument, 0, 'h'}, {0, 0, 0, 0},
    };
    int option;
    while ((option = getopt_long(argc, argv, "h", options, NULL)) != -1) {
        switch (option) {
        case 'd': b.directory = optarg; break;
        case 'p': b.port_name = optarg; break;
        case 'D': b.device = optarg; break;
        case 's': b.sysfs = optarg; break;
        case 'B': b.bus_address = optarg; break;
        case 'h': usage(stdout); return 0;
        default: usage(stderr); return 2;
        }
    }
    if (optind != argc) { usage(stderr); return 2; }
    if (geteuid() == 0 || getegid() == 0) {
        fprintf(stderr, "diagbridge: refusing to run as root\n");
        return 1;
    }
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    b.output = malloc(OUTPUT_CAPACITY);
    if (!b.output) return 1;
    ow_boot_id(b.filter.current_boot, sizeof b.filter.current_boot);
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGHUP);
    sigprocmask(SIG_BLOCK, &mask, NULL);
    signal(SIGPIPE, SIG_IGN);
    int signals = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
    if (signals < 0) { perror("diagbridge: signalfd"); return 1; }
    reset_session(&b);
    for (;;) {
        if (b.fd < 0) open_port(&b);
        struct pollfd fds[2] = {{.fd = signals, .events = POLLIN}, {.fd = b.fd, .events = POLLIN}};
        if (b.length) fds[1].events |= POLLOUT;
        int timeout = b.fd < 0 ? RESCAN_MS : b.connected ? -1 : IDLE_MS;
        if (b.following) {
            int64_t wait = b.follow_due - now_ms();
            timeout = wait < 0 ? 0 : (int)wait;
        }
        if (b.rate_skipped && (timeout < 0 || timeout > 1000)) timeout = 1000;
        int ready = poll(fds, b.fd >= 0 ? 2 : 1, timeout);
        if (ready < 0 && errno != EINTR) { perror("diagbridge: poll"); break; }
        if (fds[0].revents & POLLIN) break;
        if (b.fd < 0) continue;
        if (fds[1].revents & (POLLERR | POLLNVAL)) { close_port(&b); continue; }
        if (fds[1].revents & POLLHUP) {
            if (b.tty) { close_port(&b); continue; }
            disconnected(&b);
            poll(fds, 1, IDLE_MS);
            if (fds[0].revents & POLLIN) break;
            continue;
        }
        if (!b.connected) {
            b.connected = 1;
            reset_session(&b);
            fprintf(stderr, "diagbridge: client connected\n");
            banner(&b);
        }
        if (fds[1].revents & POLLIN) {
            unsigned char data[512];
            ssize_t got = read(b.fd, data, sizeof data);
            if (got > 0) receive(&b, data, (size_t)got);
            else if (got == 0 || (errno != EAGAIN && errno != EINTR)) {
                if (got < 0 && (errno == EIO || errno == ENODEV || errno == ENXIO)) { close_port(&b); continue; }
                disconnected(&b);
                poll(fds, 1, IDLE_MS);
                if (fds[0].revents & POLLIN) break;
                continue;
            }
        }
        if (b.following && now_ms() >= b.follow_due) {
            OwQueryStats stats = {0};
            b.limit_emit = 1;
            ow_follow_poll(&b.follow, &b.filter, &b.format, emit, &b, &stats);
            b.limit_emit = 0;
            b.follow_due = now_ms() + FOLLOW_INTERVAL_MS;
        }
        notices(&b);
        flush(&b);
    }
    stop_following(&b);
    flush(&b);
    if (b.fd >= 0) close(b.fd);
    free(b.output);
    return 0;
}
