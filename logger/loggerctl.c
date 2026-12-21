#define _GNU_SOURCE
#include "openwave/logger.h"
#include "query.h"

#include <errno.h>
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    const char *directory;
    OwFilter filter;
    OwFormat format;
    long last;
    int follow;
} Options;

static void emit_stdout(void *context, const char *text, size_t length)
{
    (void)context;
    fwrite(text, 1, length, stdout);
}

static const char *sandbox_boot_id(void)
{
    const char *id = getenv("OPENWAVE_BOOT_ID");
    return id && strlen(id) == 32 ? id : NULL;
}

static void boot_id(char *out, size_t size)
{
    const char *id = sandbox_boot_id();
    if (!id) {
        ow_boot_id(out, size);
        return;
    }
    snprintf(out, size, "%.8s-%.4s-%.4s-%.4s-%.12s", id, id + 8, id + 12, id + 16, id + 20);
}

static int show(Options *o)
{
    OwQueryStats stats = {0};
    OwFollow follow;
    if (ow_query_history(o->directory, &o->filter, o->last, &o->format, emit_stdout, NULL, &stats,
                         o->follow ? &follow : NULL)) {
        fprintf(stderr, "loggerctl: cannot read %s: %s\n", o->directory, strerror(errno));
        return 1;
    }
    fflush(stdout);
    while (o->follow) {
        if (ow_follow_poll(&follow, &o->filter, &o->format, emit_stdout, NULL, &stats)) fflush(stdout);
        usleep(250000);
    }
    if (stats.damaged) fprintf(stderr, "loggerctl: skipped %lu damaged line%s\n", stats.damaged, stats.damaged == 1 ? "" : "s");
    return 0;
}

static int status(Options *o)
{
    const char *socket_path = OPENWAVE_LOGGER_SOCKET;
    const char *override = getenv("OPENWAVE_LOGGER_SOCKET");
    if (override && *override) socket_path = override;
    struct stat st;
    int hidden = sandbox_boot_id() != NULL;
    int listening = !hidden && !stat(socket_path, &st) && S_ISSOCK(st.st_mode);
    printf("socket:    %s (%s)\n", socket_path, listening ? "present" : hidden ? "not visible here" : "missing");
    printf("directory: %s\n", o->directory);
    printf("boot:      %s\n", o->filter.current_boot);
    char **names;
    size_t count = ow_log_files(o->directory, &names);
    unsigned long long total = 0;
    for (size_t i = 0; i < count; ++i) {
        char path[4096];
        snprintf(path, sizeof path, "%s/%s", o->directory, names[i]);
        if (!stat(path, &st)) {
            total += (unsigned long long)st.st_size;
            printf("  %-32s %10lld bytes\n", names[i], (long long)st.st_size);
        }
    }
    ow_log_files_free(names, count);
    printf("stored:    %llu bytes\n", total);
    return listening || hidden ? 0 : 3;
}

static void usage(FILE *stream)
{
    fprintf(stream,
            "Usage: loggerctl [show] [--source NAME] [--code PREFIX] [--app ID] [--launch ID]\n"
            "                 [--boot current|all|ID] [--severity LEVEL] [-n N] [--json] [--follow]\n"
            "       loggerctl launch ID [--json]\n"
            "       loggerctl status\n"
            "Common: [--directory DIR]\n");
}

int main(int argc, char **argv)
{
    Options o = {.directory = OPENWAVE_LOGGER_DIRECTORY, .filter = {.boot = "current"}, .format = {.origin = OW_UNSET}};
    static const struct option options[] = {
        {"directory", required_argument, 0, 'd'}, {"source", required_argument, 0, 's'},
        {"code", required_argument, 0, 'c'}, {"app", required_argument, 0, 'a'},
        {"launch", required_argument, 0, 'l'}, {"boot", required_argument, 0, 'b'},
        {"severity", required_argument, 0, 'v'}, {"json", no_argument, 0, 'j'},
        {"follow", no_argument, 0, 'f'}, {"help", no_argument, 0, 'h'}, {0, 0, 0, 0},
    };
    int option;
    while ((option = getopt_long(argc, argv, "n:fh", options, NULL)) != -1) {
        switch (option) {
        case 'd': o.directory = optarg; break;
        case 's': o.filter.source = optarg; break;
        case 'c': o.filter.code = optarg; break;
        case 'a': o.filter.app = optarg; break;
        case 'l': o.filter.launch = optarg; break;
        case 'b': o.filter.boot = optarg; break;
        case 'v':
            o.filter.severity = ow_severity_from_name(optarg);
            if (o.filter.severity < 0) { fprintf(stderr, "loggerctl: unknown severity %s\n", optarg); return 2; }
            break;
        case 'n': o.last = strtol(optarg, NULL, 10); if (o.last <= 0) { usage(stderr); return 2; } break;
        case 'j': o.format.json = 1; break;
        case 'f': o.follow = 1; break;
        case 'h': usage(stdout); return 0;
        default: usage(stderr); return 2;
        }
    }
    boot_id(o.filter.current_boot, sizeof o.filter.current_boot);
    const char *command = optind < argc ? argv[optind++] : "show";
    if (!strcmp(command, "status")) return optind == argc ? status(&o) : (usage(stderr), 2);
    if (!strcmp(command, "launch")) {
        if (optind + 1 != argc) { usage(stderr); return 2; }
        o.filter.launch = argv[optind];
        o.filter.boot = "all";
        o.format.relative = !o.format.json;
        return show(&o);
    }
    if (strcmp(command, "show") || optind != argc) { usage(stderr); return 2; }
    return show(&o);
}
