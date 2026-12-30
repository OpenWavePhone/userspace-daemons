#include "identity.h"

#include <ctype.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

const struct service_identity identity_services[] = {
    {"appd", "appd.pid", "com.openwave.appd.service", OPENWAVE_APPD_EXECUTABLE, OPENWAVE_ROOT_SERVICE_UID, IDENTITY_SYSTEM},
    {"permissiond", "permissiond.pid", "com.openwave.permissiond.service", OPENWAVE_SERVICES_DIR "/com.openwave.permissiond/bin/permissiond", OPENWAVE_ROOT_SERVICE_UID, IDENTITY_SYSTEM},
    {"portal", "portal.pid", "openwave-portal.service", OPENWAVE_SERVICES_DIR "/openwave-portal", OPENWAVE_OCEAN_UID, IDENTITY_USER},
    {"promptd", "promptd.pid", "com.openwave.promptd.service", OPENWAVE_SERVICES_DIR "/com.openwave.promptd/bin/promptd", OPENWAVE_OCEAN_UID, IDENTITY_USER},
    {"wallpaperagentd", "wallpaper.pid", "wallpaperagentd.service", OPENWAVE_SERVICES_DIR "/wallpaperagentd", OPENWAVE_OCEAN_UID, IDENTITY_USER},
    {"powerd", "powerd.pid", "powerd.service", OPENWAVE_SERVICES_DIR "/powerd", OPENWAVE_ROOT_SERVICE_UID, IDENTITY_SYSTEM},
    {"connectivityd", "connectivityd.pid", "connectivityd.service", OPENWAVE_SERVICES_DIR "/connectivityd", OPENWAVE_ROOT_SERVICE_UID, IDENTITY_SYSTEM},
    {"ocean", OPENWAVE_SHELL_RECORD, "openwave-ocean.service", OPENWAVE_OCEAN_EXECUTABLE, OPENWAVE_OCEAN_UID, IDENTITY_SYSTEM},
    {"android", "android-agent.pid", "openwave-android.service", "/usr/libexec/openwave-android-agent", OPENWAVE_ROOT_SERVICE_UID, IDENTITY_SYSTEM},
};

const size_t identity_service_count = sizeof(identity_services) / sizeof(identity_services[0]);

/*
 * Services that are not part of the base system register themselves with a drop-in file,
 * <OPENWAVE_IDENTITY_DIR>/<name>.identity, installed by their package into the immutable image:
 *
 *   record=<name>.pid
 *   unit=<unit>.service
 *   executable=/System/Services/...
 *   uid=<number>
 *   scope=system|user
 *
 * The built-in table always wins, the directory and the file must be owned by the trust owner and
 * not writable by anyone else, and the executable must live below the service tree.
 *
 * Another shell than Ocean does the same with record=shell.pid. Its program may also live in /usr.
 */
#define DROPIN_SLOTS 8
#define DROPIN_FIELD 256

static struct dropin {
    struct service_identity identity;
    char name[64];
    char record[DROPIN_FIELD];
    char unit[DROPIN_FIELD];
    char executable[DROPIN_FIELD];
} dropins[DROPIN_SLOTS];
static unsigned next_slot;

static int valid_name(const char *name, int allow_dot)
{
    if (!*name || strlen(name) >= 64)
        return 0;
    for (const char *c = name; *c; ++c)
        if (!isalnum((unsigned char)*c) && *c != '-' && *c != '_' && !(allow_dot && (*c == '.' || *c == '@')))
            return 0;
    return 1;
}

static int owned_and_closed(const struct stat *info)
{
    return info->st_uid == OPENWAVE_OWNER_UID && !(info->st_mode & 022);
}

static int below(const char *path, const char *directory)
{
    size_t length = strlen(directory);
    return !strncmp(path, directory, length) && path[length] == '/';
}

static const struct service_identity *dropin_find(const char *name)
{
    if (!valid_name(name, 0))
        return NULL;
    int directory = open(OPENWAVE_IDENTITY_DIR, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (directory < 0)
        return NULL;
    struct stat info;
    char file[96];
    int descriptor = -1;
    if (fstat(directory, &info) == 0 && owned_and_closed(&info)
            && snprintf(file, sizeof(file), "%s.identity", name) < (int)sizeof(file))
        descriptor = openat(directory, file, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    close(directory);
    if (descriptor < 0)
        return NULL;
    if (fstat(descriptor, &info) || !S_ISREG(info.st_mode) || !owned_and_closed(&info) || info.st_size > 4096) {
        close(descriptor);
        return NULL;
    }
    char text[4097];
    ssize_t length = read(descriptor, text, sizeof(text) - 1);
    close(descriptor);
    if (length <= 0)
        return NULL;
    text[length] = 0;
    struct dropin *slot = &dropins[next_slot++ % DROPIN_SLOTS];
    memset(slot, 0, sizeof(*slot));
    int have_record = 0, have_unit = 0, have_executable = 0, have_uid = 0, have_scope = 0;
    char *cursor = text, *line;
    while ((line = strsep(&cursor, "\n"))) {
        char *value = strchr(line, '=');
        if (!value)
            continue;
        *value++ = 0;
        if (!strcmp(line, "record") && strlen(value) < DROPIN_FIELD) {
            strcpy(slot->record, value);
            have_record = valid_name(value, 1);
        } else if (!strcmp(line, "unit") && strlen(value) < DROPIN_FIELD) {
            strcpy(slot->unit, value);
            have_unit = valid_name(value, 1) && strlen(value) > 8 && !strcmp(value + strlen(value) - 8, ".service");
        } else if (!strcmp(line, "executable") && strlen(value) < DROPIN_FIELD) {
            strcpy(slot->executable, value);
            have_executable = *value == '/' && !strstr(value, "..");
        } else if (!strcmp(line, "uid")) {
            char *end;
            unsigned long uid = strtoul(value, &end, 10);
            if (*value && !*end && uid < 65535) {
                slot->identity.process_uid = (uid_t)uid;
                have_uid = 1;
            }
        } else if (!strcmp(line, "scope")) {
            if (!strcmp(value, "system")) { slot->identity.scope = IDENTITY_SYSTEM; have_scope = 1; }
            else if (!strcmp(value, "user")) { slot->identity.scope = IDENTITY_USER; have_scope = 1; }
        }
    }
    if (!(have_record && have_unit && have_executable && have_uid && have_scope))
        return NULL;
    if (!below(slot->executable, OPENWAVE_SERVICES_DIR)
            && !(!strcmp(slot->record, OPENWAVE_SHELL_RECORD) && below(slot->executable, OPENWAVE_PROGRAMS_DIR)))
        return NULL;
    snprintf(slot->name, sizeof(slot->name), "%s", name);
    slot->identity.name = slot->name;
    slot->identity.record = slot->record;
    slot->identity.unit = slot->unit;
    slot->identity.executable = slot->executable;
    return &slot->identity;
}

const struct service_identity *identity_find(const char *name)
{
    for (size_t index = 0; index < identity_service_count; ++index)
        if (!strcmp(name, identity_services[index].name))
            return &identity_services[index];
    return dropin_find(name);
}
