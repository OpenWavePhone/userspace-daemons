#ifndef OPENWAVE_IDENTITYD_H
#define OPENWAVE_IDENTITYD_H

#include <stddef.h>
#include <sys/types.h>

#ifndef OPENWAVE_SERVICES_DIR
#define OPENWAVE_SERVICES_DIR "/System/Services"
#endif
#ifndef OPENWAVE_APPD_EXECUTABLE
#define OPENWAVE_APPD_EXECUTABLE OPENWAVE_SERVICES_DIR "/com.openwave.appd/bin/appd"
#endif
#ifndef OPENWAVE_OCEAN_UID
#define OPENWAVE_OCEAN_UID 1000
#endif
#ifndef OPENWAVE_ROOT_SERVICE_UID
#define OPENWAVE_ROOT_SERVICE_UID 0
#endif
#ifndef OPENWAVE_OCEAN_EXECUTABLE
#define OPENWAVE_OCEAN_EXECUTABLE "/System/Applications/com.openwave.shell/bin/ocean-launcher"
#endif
#ifndef OPENWAVE_PROGRAMS_DIR
#define OPENWAVE_PROGRAMS_DIR "/usr"
#endif
/* Whoever holds this record is the current shell. Only one shell can hold it at a time. */
#define OPENWAVE_SHELL_RECORD "shell.pid"
#ifndef OPENWAVE_RUNTIME_DIR
#define OPENWAVE_RUNTIME_DIR "/run/openwave"
#endif
#ifndef OPENWAVE_PROC_DIR
#define OPENWAVE_PROC_DIR "/proc"
#endif
#ifndef OPENWAVE_OWNER_UID
#define OPENWAVE_OWNER_UID 0
#endif
#ifndef OPENWAVE_IDENTITY_DIR
#define OPENWAVE_IDENTITY_DIR "/etc/openwave/identity.d"
#endif
#ifndef OPENWAVE_SOCKET_PATH
#define OPENWAVE_SOCKET_PATH "/run/openwave/identity.sock"
#endif

enum identity_scope {
    IDENTITY_SYSTEM,
    IDENTITY_USER
};

struct service_identity {
    const char *name;
    const char *record;
    const char *unit;
    const char *executable;
    uid_t process_uid;
    enum identity_scope scope;
};

extern const struct service_identity identity_services[];
extern const size_t identity_service_count;

const struct service_identity *identity_find(const char *name);

#endif
