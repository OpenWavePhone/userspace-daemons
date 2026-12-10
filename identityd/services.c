#include "identity.h"

#include <string.h>

const struct service_identity identity_services[] = {
    {"appd", "appd.pid", "com.openwave.appd.service", OPENWAVE_APPD_EXECUTABLE, OPENWAVE_ROOT_SERVICE_UID, IDENTITY_SYSTEM},
    {"permissiond", "permissiond.pid", "com.openwave.permissiond.service", OPENWAVE_SERVICES_DIR "/com.openwave.permissiond/bin/permissiond", OPENWAVE_ROOT_SERVICE_UID, IDENTITY_SYSTEM},
    {"portal", "portal.pid", "openwave-portal.service", OPENWAVE_SERVICES_DIR "/openwave-portal", OPENWAVE_OCEAN_UID, IDENTITY_USER},
    {"promptd", "promptd.pid", "com.openwave.promptd.service", OPENWAVE_SERVICES_DIR "/com.openwave.promptd/bin/promptd", OPENWAVE_OCEAN_UID, IDENTITY_USER},
    {"wallpaperagentd", "wallpaper.pid", "wallpaperagentd.service", OPENWAVE_SERVICES_DIR "/wallpaperagentd", OPENWAVE_OCEAN_UID, IDENTITY_USER},
    {"powerd", "powerd.pid", "powerd.service", OPENWAVE_SERVICES_DIR "/powerd", OPENWAVE_ROOT_SERVICE_UID, IDENTITY_SYSTEM},
    {"connectivityd", "connectivityd.pid", "connectivityd.service", OPENWAVE_SERVICES_DIR "/connectivityd", OPENWAVE_ROOT_SERVICE_UID, IDENTITY_SYSTEM},
    {"ocean", "ocean.pid", "openwave-ocean.service", OPENWAVE_OCEAN_EXECUTABLE, OPENWAVE_OCEAN_UID, IDENTITY_SYSTEM},
    {"android", "android-agent.pid", "openwave-android.service", "/usr/libexec/openwave-android-agent", OPENWAVE_ROOT_SERVICE_UID, IDENTITY_SYSTEM},
    {"diagbridge", "diagbridge.pid", "diagbridge.service", OPENWAVE_SERVICES_DIR "/diagbridge", OPENWAVE_DIAGNOSTICS_UID, IDENTITY_SYSTEM},
};

const size_t identity_service_count = sizeof(identity_services) / sizeof(identity_services[0]);

const struct service_identity *identity_find(const char *name)
{
    for (size_t index = 0; index < identity_service_count; ++index)
        if (!strcmp(name, identity_services[index].name))
            return &identity_services[index];
    return NULL;
}
