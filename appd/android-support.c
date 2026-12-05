#include "appd.h"
#include <string.h>
#include <sys/stat.h>

#define SUPPORT_ID "org.openwave.androidsupport"
#define SUPPORT_ROOT "/Applications/org.openwave.androidsupport"
#define SUPPORT_TARGET "com.openwave.settings"
#define SUPPORT_LINK "openwave-settings:android"
#define SUPPORT_ICON "/usr/share/openwave-android/icon.svg"

static gboolean installed(void)
{
    struct stat st;
    return lstat(SUPPORT_ROOT "/libexec", &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == 0 && !(st.st_mode & 0022);
}

void appd_android_support_scan(Manager *m, GHashTable *candidates)
{
    (void)m;
    if (!installed() || g_hash_table_contains(candidates, SUPPORT_ID)) return;
    App *app = g_new0(App, 1);
    app->id = g_strdup(SUPPORT_ID);
    app->name = g_strdup("Android Support");
    app->icon = g_filename_to_uri(SUPPORT_ICON, NULL, NULL);
    if (!app->icon) app->icon = g_strdup("");
    app->manifest = g_strdup("");
    app->bundle = g_strdup("");
    app->digest = g_compute_checksum_for_string(G_CHECKSUM_SHA256, SUPPORT_ID " " SUPPORT_TARGET " " SUPPORT_LINK, -1);
    app->permissions = g_new0(char *, 1);
    app->opens = g_new0(char *, 1);
    app->mime_types = g_new0(char *, 1);
    app->argv = g_new0(char *, 2);
    app->argv[0] = g_strdup("");
    app->version = g_strdup("");
    app->developer = g_strdup("OpenWave");
    app->state = g_strdup("Stopped");
    app->error = g_strdup("");
    app->comment = g_strdup("Run Android applications");
    app->single = TRUE;
    app->visible = TRUE;
    app->settings_link = TRUE;
    g_hash_table_insert(candidates, g_strdup(app->id), app);
}

gboolean appd_system_bundle(const char *name)
{
    return name && !strcmp(name, SUPPORT_ID);
}

App *appd_launch_target(Manager *m, App *app)
{
    return app && app->settings_link ? appd_lookup(m, SUPPORT_TARGET) : app;
}

const char *appd_settings_link(App *app)
{
    return app && app->settings_link ? SUPPORT_LINK : NULL;
}
