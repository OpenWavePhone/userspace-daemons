#ifndef APPD_H
#define APPD_H

#include <string.h>
#include "preferences.h"
#include <gio/gio.h>
#include <sys/types.h>
#include "desktop.h"
#include "mimeapps.h"

#define APPD_NAME "org.openwave.Applications"
#define APPD_PATH "/org/openwave/Applications"
#define APPD_INTERFACE "org.openwave.Applications1"
#ifndef APPD_ANDROID_ROOT
#define APPD_ANDROID_ROOT "/var/lib/openwave/app-identities/android"
#endif
#define APPD_ANDROID_INSTALLER "system.android-installer"
#define APPD_PACKAGE_INSTALLER "system.package-installer"

typedef struct App App;
typedef struct Instance Instance;
typedef struct Manager Manager;

/* What an application may do at the moment. background.c decides it. */
typedef enum { APPD_ON_SCREEN, APPD_FINISHING, APPD_ASLEEP, APPD_REFRESHING } AppdActivity;

struct App {
    char *id;
    char *name;
    char *icon;
    char *manifest;
    char *bundle;
    char *digest;
    char **permissions;
    char **opens;
    char **mime_types;
    char *version;
    char *developer;
    char **argv;
    gboolean paths;
    gboolean single;
    gboolean under_status_bar;
    gboolean windowless;
    gboolean background_refresh;
    int ui_scale;
    gboolean library_decided;
    gboolean library_granted;
    gboolean removing;
    char *state;
    char *error;
    gboolean android;
    char *package;
    gint64 android_hold;
    char *desktop_id;
    char *comment;
    char *generic_name;
    char **categories;
    char **schemes;
    char *presentation;
    gboolean linux_app;
    gboolean visible;
    gboolean removable;
    gboolean settings_link;
};

struct Instance {
    Manager *manager;
    App *app;
    GPid pid;
    guint deadline;
    gboolean stopping;
    guint64 start_time;
    char *cgroup;
    uid_t uid;
    gid_t render_gid;
    gid_t storage_gid;
    gboolean library;
    char *library_staging;
    char *runtime;
    char *data;
    gboolean storage_changed;
    gboolean namespace_sandboxed;
    int namespace_fds[4];
    int output_fds[2];
    char *launch_id;
    gint64 launch_requested;
    gint64 launched_at;
    AppdActivity activity;
    guint rest_timer;
    GCancellable *squeeze;
    gint64 asleep_since;
};

struct Manager {
    GDBusConnection *bus;
    GMainLoop *loop;
    GHashTable *apps;
    GPtrArray *instances;
    char *renderer;
    guint renderer_pid;
    guint shell_pid; /* a shell that runs without registering */
    uid_t uid;
    gid_t gid;
    char *user;
    char *home;
    char *runtime;
    char *state_dir;
    char *cgroup_root;
    guint shutdown_ms;
    guint pids_max;
    char **on_screen; /* applications; NULL if the shell doesn't say */
    guint finish_seconds;
    guint refresh_seconds;
    guint refresh_timer;
    gboolean no_refresh; /* the user has turned it off */
    gboolean ready;
    gboolean quitting;
    GPtrArray *monitors;
    guint scan_timer;
    guint registration;
    guint owner;
    guint subscription;
    guint services_registration;
    char *permission_peer;
    char *permission_correlation;
    guint64 services_sequence;
    GHashTable *pending;
    GPtrArray *held; /* launches that wait for the previous process of the application to end */
    char *session;
    char *details_request;
    gint64 details_time;
    char *public_preferences;
    GHashTable *android_apps;
    struct AndroidState *android;
    DesktopPaths *desktop;
    GPtrArray *desktop_entries;
    GHashTable *desktop_ids;
    char *mimeapps_digest;
    gboolean defaults_ready;
    char *launch_id;
    gint64 launch_requested;
};

G_BEGIN_DECLS

void appd_trace(int severity, const char *code, const char *launch, const char *app, const char *stage,
    const char *status, gint64 since, guint process, const char *message);
void appd_trace_context(Manager *manager, const char *launch, gint64 requested);

gboolean appd_configuration(Manager *manager, const char *path, GError **error);
gboolean appd_verified_file(const char *path, gboolean executable, GError **error);
void appd_registry_scan(Manager *manager);
void appd_android_support_scan(Manager *manager, GHashTable *candidates);
App *appd_launch_target(Manager *manager, App *app);
void appd_application_ended(Manager *manager, const char *id);
gboolean appd_system_bundle(const char *name);
const char *appd_settings_link(App *app);
void appd_registry_watch(Manager *manager);
GVariant *appd_info(Manager *manager, App *app, Instance *instance);
void appd_info_desktop(GVariantBuilder *info, App *app);
Instance *appd_instance(Manager *manager, App *app);
void appd_emit(Manager *manager, const char *signal, GVariant *parameters);
void appd_state(Manager *manager, App *app, const char *state, const char *error);
gboolean appd_arguments(App *app, char **arguments, GError **error);
gboolean appd_launch(Manager *manager, App *app, char **arguments, GError **error);
char *appd_deliver_file(Instance *instance, const char *path, GError **error);
gboolean appd_launch_file(Manager *manager, App *app, const char *path, GError **error);
void appd_activate(Manager *manager, Instance *instance, char **arguments);
void appd_terminate(Manager *manager, App *app);
void appd_ask_to_refresh(Instance *instance, guint milliseconds);
void appd_wake(Instance *instance);
void appd_started(Instance *instance);
void appd_forget(Instance *instance);
void appd_refreshed(Instance *instance);
void appd_allow_refresh(Manager *manager, gboolean allowed);
void appd_set_on_screen(Manager *manager, char **ids);
const char *appd_activity(Instance *instance);
void appd_renderer_lost(Manager *manager);
gboolean appd_session_update(gpointer manager);
void appd_stop_all(Manager *manager);
void appd_recover(Manager *manager);
gboolean appd_watch_children(Manager *manager, GError **error);
gboolean appd_deploy_child_exited(Manager *manager, GPid pid, int status);
void appd_deploy_peer_gone(Manager *manager, const char *name);
void appd_trash_dispatch(Manager *manager, Instance *caller, const char *sender, const char *member, GVariant *parameters,
    GDBusMethodInvocation *call);
void appd_trash_peer_gone(const char *sender);
gboolean appd_register_bus(Manager *manager, GError **error);
gboolean appd_credentials(Manager *manager, const char *sender, guint *uid, guint *pid);
Instance *appd_caller(Manager *manager, guint uid, guint pid);
GVariant *appd_identity(Manager *manager, Instance *instance, guint pid);
gboolean appd_trusted_app(App *app);
GVariant *appd_file_associations(Manager *manager);
gboolean appd_set_file_default(Manager *manager, const char *extension, const char *id, GError **error);
char *appd_type_key(const char *type);
char *appd_detect_type(const char *path, GError **error);
gboolean appd_handler_valid(Manager *m, const char *type, const char *id);
GVariant *appd_resolve_file(Manager *m, const char *path, GError **error);
gboolean appd_clear_file_defaults(Manager *m, const char *id, GError **error);
void appd_app_free(gpointer app);
void appd_desktop_scan(Manager *m, GHashTable *candidates);
void appd_desktop_attach_android(Manager *m);
void appd_desktop_sync_android(Manager *m);
void appd_desktop_sync_user(Manager *m);
App *appd_app_for_desktop_id(Manager *m, const char *desktop_id);
char **appd_mime_parents(const char *type);
GVariant *appd_default_categories(Manager *m);
GVariant *appd_get_default_category(Manager *m, const char *category, GError **error);
gboolean appd_set_default_category(Manager *m, const char *category, const char *id, GError **error);
GVariant *appd_default_file_handler(Manager *m, const char *type, GError **error);
gboolean appd_clear_file_default(Manager *m, const char *type, GError **error);
GVariant *appd_supported_types(Manager *m, const char *id, GError **error);
GVariant *appd_resolve_uri(Manager *m, const char *uri, GError **error);
void appd_defaults_refresh(Manager *m);
void appd_desktop_prepare(Manager *m);
void appd_desktop_migrate(Manager *m);
const char *appd_app_kind(App *app);
void appd_prune_file_defaults(Manager *m);
GVariant *appd_storage_info(Manager *m, App *app);
void appd_revoke(Manager *manager, App *app);

gboolean appd_prepare_isolation(Manager *manager, Instance *instance, GError **error);
int appd_enforce_isolation(Instance *instance);
void appd_release_isolation(Instance *instance);
gboolean appd_publish_preferences(gpointer manager);
gboolean appd_preferences_store(Manager *manager, const AppdPreferenceChange *change, GError **error);
gboolean appd_publish_sockets(Manager *manager);
/* The compositor's socket in the session runtime directory. Configure it for appd and the compositor alike. */
static inline const char *appd_wayland_socket(void)
{
    const char *name = g_getenv("OPENWAVE_WAYLAND_SOCKET");
    return name && *name && strlen(name) <= 64 && !strchr(name, '/') && strcmp(name, ".") && strcmp(name, "..")
        ? name : "wayland-0";
}

App *appd_read_bundle(const char *directory);
char *appd_create_webapp(Manager *manager, Instance *caller, guint pid,
    const char *name, const char *url, const guint8 *icon, gsize icon_size, GError **error);
gboolean appd_update_webapp_icon(Manager *manager, Instance *caller, guint pid, const guint8 *icon, gsize icon_size, GError **error);
gboolean appd_validate_bundle(App *app, GError **error);
gboolean appd_is_webapp(App *app);
const char *appd_engine_bundle(App *app);
gboolean appd_webapp_pending(App *app);
gboolean appd_is_managed(App *app);
void appd_uninstall_application(Manager *manager, Instance *caller, guint pid, gboolean from_shell, const char *id, GDBusMethodInvocation *call);
void appd_deploy_remove(Manager *manager, const char *id, GDBusMethodInvocation *call);
void appd_recover_uninstalls(Manager *manager);

const char *appd_legacy_id(App *app);
gboolean appd_prepare_storage(Manager *manager, Instance *instance, GError **error);
gboolean appd_prepare_namespace(Instance *instance, GError **error);
int appd_enter_namespace(Instance *instance);
void appd_close_namespace(Instance *instance);
gboolean appd_register_services(Manager *manager, GError **error);
gboolean appd_register_deploy(Manager *manager, GError **error);
void appd_services_event(Manager *manager, const char *event, App *app, Instance *instance);
int appd_install_seccomp(void);

#define APPD_ANDROID_PREFIX "org.openwave.android."
void appd_android_start(Manager *manager);
gboolean appd_android_input(Manager *manager, const char *action, const char *value);
App *appd_lookup(Manager *manager, const char *id);
GVariant *appd_android_info(Manager *manager, App *app);
gboolean appd_android_launch(Manager *manager, App *app, GError **error);
gboolean appd_android_launch_uri(Manager *manager, App *app, const char *uri, GError **error);
gboolean appd_android_uninstall(Manager *manager, App *app, GDBusMethodInvocation *call, GError **error);
void appd_android_terminate(Manager *manager, App *app);
typedef void (*AppdStopped)(Manager *manager, gpointer data);
void appd_android_force_stop(Manager *manager, App *app, AppdStopped stopped, gpointer data);
gboolean appd_android_open_screen(Manager *manager, App *app, const char *screen, GError **error);
void appd_application_action(Manager *manager, const char *id, const char *action, GDBusMethodInvocation *call);
gboolean appd_android_child_exited(Manager *manager, GPid pid, int status);

G_END_DECLS
#endif
