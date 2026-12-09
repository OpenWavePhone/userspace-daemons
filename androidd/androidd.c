#define _GNU_SOURCE
#include "../appd/uninstall-storage.h"
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define ANDROID_ROOT "/Applications/org.openwave.androidsupport"
#define ANDROID_DATA "/var/lib/waydroid-user/data"
#define PACKAGE_PATTERN "\\A[A-Za-z][A-Za-z0-9_]*(?:\\.[A-Za-z][A-Za-z0-9_]*)+\\z"
#define PACKAGE_LIMIT 128
#define ANDROID_MANAGER ANDROID_ROOT "/libexec/waydroidd"
#define ANDROID_INFO ANDROID_ROOT "/share/openwave-android/android-info.json"
#define START_SCRIPT "/usr/libexec/openwave-android-start"
#define SETTINGS_DIRECTORY "/var/lib/openwave-android"
#define START_ON_BOOT SETTINGS_DIRECTORY "/start-on-boot"
#define SETTINGS_LABEL "system_u:system_r:openwave_settings_t:s0"
#define APPD_LABEL "system_u:system_r:openwave_appd_t:s0"
#define SYSTEM_LABEL "system_u:system_r:openwave_system_t:s0"

static const char introspection[] =
    "<node>"
    "  <interface name='org.openwave.Android1'>"
    "    <method name='GetState'><arg type='a{sv}' name='state' direction='out'/></method>"
    "    <method name='Start'/>"
    "    <method name='Stop'/>"
    "    <method name='Restart'/>"
    "    <method name='SetStartOnBoot'><arg type='b' name='enabled' direction='in'/></method>"
    "    <method name='PurgeData'/>"
    "    <method name='ClearAppStorage'><arg type='s' name='package' direction='in'/><arg type='s' name='scope' direction='in'/></method>"
    "    <signal name='StateChanged'><arg type='a{sv}' name='state'/></signal>"
    "  </interface>"
    "</node>";

typedef enum { CALLER_NONE, CALLER_LIMITED, CALLER_FULL } Caller;

typedef struct {
    GDBusConnection *bus;
    GMainLoop *loop;
    char *state;
    char *error;
    gboolean installed;
    gboolean busy;
    gboolean restart_pending;
} Agent;

static gboolean package_installed(void)
{
    struct stat metadata;
    return !lstat(ANDROID_MANAGER, &metadata) && S_ISREG(metadata.st_mode) && metadata.st_uid == 0
        && !(metadata.st_mode & (S_IWGRP | S_IWOTH));
}

static gboolean start_on_boot(void)
{
    g_autofree char *contents = NULL;
    if (!g_file_get_contents(START_ON_BOOT, &contents, NULL, NULL)) return TRUE;
    return !g_str_has_prefix(contents, "no");
}

static gboolean write_start_on_boot(gboolean enabled, GError **error)
{
    if (g_mkdir_with_parents(SETTINGS_DIRECTORY, 0755) && errno != EEXIST) {
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno), "Cannot create the Android settings folder");
        return FALSE;
    }
    return g_file_set_contents_full(START_ON_BOOT, enabled ? "yes\n" : "no\n", -1,
                                    G_FILE_SET_CONTENTS_CONSISTENT, 0644, error);
}

static gboolean manager_running(void)
{
    int status = 0;
    char *argv[] = {"/usr/bin/systemctl", "--quiet", "is-active", "waydroid.service", NULL};
    if (!g_spawn_sync(NULL, argv, NULL, G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
                      NULL, NULL, NULL, NULL, &status, NULL))
        return FALSE;
    return g_spawn_check_wait_status(status, NULL);
}

static GVariant *state_variant(Agent *agent)
{
    GVariantBuilder builder;
    g_variant_builder_init(&builder, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&builder, "{sv}", "installed", g_variant_new_boolean(agent->installed));
    g_variant_builder_add(&builder, "{sv}", "state", g_variant_new_string(agent->state));
    g_variant_builder_add(&builder, "{sv}", "startOnBoot", g_variant_new_boolean(start_on_boot()));
    g_variant_builder_add(&builder, "{sv}", "busy", g_variant_new_boolean(agent->busy));
    g_variant_builder_add(&builder, "{sv}", "error", g_variant_new_string(agent->error ? agent->error : ""));
    g_autofree char *info = NULL;
    gsize length = 0;
    if (agent->installed && g_file_get_contents(ANDROID_INFO, &info, &length, NULL) && length < 65536
        && g_utf8_validate(info, (gssize)length, NULL))
        g_variant_builder_add(&builder, "{sv}", "info", g_variant_new_string(info));
    else
        g_variant_builder_add(&builder, "{sv}", "info", g_variant_new_string("{}"));
    return g_variant_builder_end(&builder);
}

static void set_state(Agent *agent, const char *state, const char *error)
{
    g_free(agent->state);
    agent->state = g_strdup(state);
    g_free(agent->error);
    agent->error = g_strdup(error ? error : "");
    g_dbus_connection_emit_signal(agent->bus, NULL, "/org/openwave/Android", "org.openwave.Android1",
                                  "StateChanged", g_variant_new_tuple((GVariant *[]){state_variant(agent)}, 1), NULL);
}

static void refresh(Agent *agent)
{
    const gboolean installed = package_installed();
    if (installed == agent->installed && (installed || !strcmp(agent->state, "not-installed"))) return;
    agent->installed = installed;
    if (agent->busy) return;
    set_state(agent, !installed ? "not-installed" : manager_running() ? "running" : "stopped", NULL);
}

static void run_operation(Agent *agent, const char *operation);

static void operation_finished(GObject *source, GAsyncResult *result, gpointer data)
{
    Agent *agent = data;
    const char *operation = g_object_get_data(source, "operation");
    g_autoptr(GError) error = NULL;
    const gboolean ok = g_subprocess_wait_check_finish(G_SUBPROCESS(source), result, &error);
    agent->busy = FALSE;
    agent->installed = package_installed();
    if (!strcmp(operation, "start")) {
        set_state(agent, ok ? "running" : "failed", ok ? NULL : "Android did not start. See /run/openwave/android-start.log.");
    } else {
        set_state(agent, agent->installed ? (manager_running() ? "running" : "stopped") : "not-installed",
                  ok ? NULL : "Android did not stop cleanly.");
        if (agent->restart_pending && agent->installed) {
            agent->restart_pending = FALSE;
            run_operation(agent, "start");
        }
    }
    g_object_unref(source);
}

static void run_operation(Agent *agent, const char *operation)
{
    const char *start[] = {START_SCRIPT, NULL};
    const char *stop[] = {"/usr/bin/systemctl", "stop", "waydroid.service", NULL};
    const gboolean starting = !strcmp(operation, "start");
    g_autoptr(GError) error = NULL;
    g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE
                                                                        | G_SUBPROCESS_FLAGS_STDERR_SILENCE);
    g_subprocess_launcher_set_environ(launcher, (char *[]){"PATH=/usr/sbin:/usr/bin:/sbin:/bin", "LANG=C.UTF-8", NULL});
    GSubprocess *process = g_subprocess_launcher_spawnv(launcher, starting ? start : stop, &error);
    if (!process) {
        set_state(agent, "failed", error->message);
        return;
    }
    agent->busy = TRUE;
    g_object_set_data_full(G_OBJECT(process), "operation", g_strdup(operation), g_free);
    set_state(agent, starting ? "starting" : "stopping", NULL);
    g_subprocess_wait_check_async(process, NULL, operation_finished, agent);
}

static Caller caller_class(GDBusConnection *bus, const char *sender)
{
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "GetConnectionCredentials", g_variant_new("(s)", sender),
        G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
    if (!reply) return CALLER_NONE;
    g_autoptr(GVariant) fields = g_variant_get_child_value(reply, 0);
    guint uid;
    const char *label = NULL;
    if (!g_variant_lookup(fields, "UnixUserID", "u", &uid)
        || !g_variant_lookup(fields, "LinuxSecurityLabel", "^&ay", &label))
        return CALLER_NONE;
    if (!strcmp(label, SETTINGS_LABEL)) return CALLER_FULL;
    if (uid != 0) return CALLER_NONE;
    if (!strcmp(label, SYSTEM_LABEL)) return CALLER_FULL;
    if (!strcmp(label, APPD_LABEL)) return CALLER_LIMITED;
    return CALLER_NONE;
}

static gboolean under(const char *point, const char *root)
{
    size_t length = strlen(root);
    return !strncmp(point, root, length) && (point[length] == '\0' || point[length] == '/');
}

static gboolean data_mounted(void)
{
    g_autofree char *mountinfo = NULL;
    if (!g_file_get_contents("/proc/self/mountinfo", &mountinfo, NULL, NULL)) return TRUE;
    g_auto(GStrv) lines = g_strsplit(mountinfo, "\n", -1);
    for (char **line = lines; *line && **line; ++line) {
        g_auto(GStrv) fields = g_strsplit(*line, " ", 6);
        if (g_strv_length(fields) < 5) return TRUE;
        if (strchr(fields[4], '\\') || under(fields[4], "/var/lib/waydroid") || under(fields[4], "/var/lib/waydroid-user"))
            return TRUE;
    }
    return FALSE;
}

static gboolean purge_data(GError **error)
{
    if (data_mounted()) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY, "Android data is still in use");
        return FALSE;
    }
    const char *argv[] = {"/bin/rm", "-rf", "/var/lib/waydroid", "/var/lib/waydroid-user", NULL};
    int status = 0;
    if (!g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
                      NULL, NULL, NULL, NULL, &status, error))
        return FALSE;
    return g_spawn_check_wait_status(status, error);
}

static gboolean clear_app_storage(const char *package, gboolean data, GError **error)
{
    static const char *const caches[] = {"cache", "code_cache", NULL};
    const char *const private_roots[] = {"data", "user_de/0", NULL};
    gboolean okay = TRUE;
    for (guint i = 0; okay && private_roots[i]; ++i) {
        g_autofree char *root = g_build_filename(private_roots[i], package, NULL);
        if (data) okay = appd_empty_directory(ANDROID_DATA, root, caches, error);
        for (guint j = 0; okay && caches[j]; ++j) {
            g_autofree char *cache = g_build_filename(root, caches[j], NULL);
            okay = appd_empty_directory(ANDROID_DATA, cache, NULL, error);
        }
    }
    if (okay) {
        g_autofree char *shared = g_build_filename("media/0/Android/data", package, data ? NULL : "cache", NULL);
        okay = appd_empty_directory(ANDROID_DATA, shared, NULL, error);
    }
    return okay;
}

static void method_call(GDBusConnection *bus, const char *sender, const char *path, const char *interface,
                        const char *method, GVariant *parameters, GDBusMethodInvocation *invocation, gpointer data)
{
    (void)path;
    (void)interface;
    Agent *agent = data;
    const Caller caller = caller_class(bus, sender);
    const gboolean limited_method = !strcmp(method, "GetState") || !strcmp(method, "Start")
        || !strcmp(method, "ClearAppStorage");
    if (caller == CALLER_NONE || (caller == CALLER_LIMITED && !limited_method)) {
        g_dbus_method_invocation_return_dbus_error(invocation, "org.freedesktop.DBus.Error.AccessDenied",
                                                   "Only Settings may control Android support.");
        return;
    }
    refresh(agent);
    if (!strcmp(method, "ClearAppStorage")) {
        const char *package, *scope;
        g_variant_get(parameters, "(&s&s)", &package, &scope);
        if (strlen(package) > PACKAGE_LIMIT || !g_regex_match_simple(PACKAGE_PATTERN, package, 0, 0)
            || !strcmp(package, "com.openwave.tinh") || (strcmp(scope, "cache") && strcmp(scope, "data"))) {
            g_dbus_method_invocation_return_dbus_error(invocation, "org.openwave.Android1.Error.Invalid",
                                                       "That Android application cannot be cleared.");
            return;
        }
        g_autoptr(GError) error = NULL;
        if (!clear_app_storage(package, !strcmp(scope, "data"), &error)) {
            g_message("openwave-android: clearing %s failed: %s", package, error->message);
            g_dbus_method_invocation_return_dbus_error(invocation, "org.openwave.Android1.Error.Failed",
                                                       "Android storage could not be cleared.");
            return;
        }
        g_dbus_method_invocation_return_value(invocation, NULL);
        return;
    }
    if (!strcmp(method, "GetState")) {
        g_dbus_method_invocation_return_value(invocation, g_variant_new_tuple((GVariant *[]){state_variant(agent)}, 1));
        return;
    }
    if (!strcmp(method, "SetStartOnBoot")) {
        gboolean enabled = FALSE;
        g_autoptr(GError) error = NULL;
        g_variant_get(parameters, "(b)", &enabled);
        if (!write_start_on_boot(enabled, &error)) {
            g_dbus_method_invocation_return_gerror(invocation, error);
            return;
        }
        set_state(agent, agent->state, agent->error);
        g_dbus_method_invocation_return_value(invocation, NULL);
        return;
    }
    if (!strcmp(method, "PurgeData")) {
        g_autoptr(GError) error = NULL;
        if (agent->installed || agent->busy) {
            g_dbus_method_invocation_return_dbus_error(invocation, "org.openwave.Android1.Error.Installed",
                                                       "Remove Android support before deleting its data.");
            return;
        }
        if (!purge_data(&error)) {
            g_dbus_method_invocation_return_dbus_error(invocation, "org.openwave.Android1.Error.Failed",
                                                       "Android data could not be deleted.");
            return;
        }
        g_dbus_method_invocation_return_value(invocation, NULL);
        return;
    }
    if (!agent->installed) {
        g_dbus_method_invocation_return_dbus_error(invocation, "org.openwave.Android1.Error.NotInstalled",
                                                   "Android support is not installed.");
        return;
    }
    if (agent->busy) {
        g_dbus_method_invocation_return_dbus_error(invocation, "org.openwave.Android1.Error.Busy",
                                                   "Android is already starting or stopping.");
        return;
    }
    if (!strcmp(method, "Start")) {
        if (strcmp(agent->state, "running")) run_operation(agent, "start");
    } else if (!strcmp(method, "Stop")) {
        run_operation(agent, "stop");
    } else if (!strcmp(method, "Restart")) {
        agent->restart_pending = TRUE;
        run_operation(agent, "stop");
    }
    g_dbus_method_invocation_return_value(invocation, NULL);
}

static gboolean poll_package(gpointer data)
{
    refresh(data);
    return G_SOURCE_CONTINUE;
}

static gboolean quality_assurance_boot(void)
{
    g_autofree char *cmdline = NULL;
    if (!g_file_get_contents("/proc/cmdline", &cmdline, NULL, NULL)) return FALSE;
    g_autofree char *padded = g_strdup_printf(" %s ", g_strstrip(cmdline));
    return strstr(padded, " openwave.qa=waydroid ") != NULL;
}

static void bus_acquired(GDBusConnection *bus, const char *name, gpointer data)
{
    (void)name;
    Agent *agent = data;
    static const GDBusInterfaceVTable vtable = {method_call, NULL, NULL, {0}};
    g_autoptr(GDBusNodeInfo) node = g_dbus_node_info_new_for_xml(introspection, NULL);
    agent->bus = bus;
    if (!g_dbus_connection_register_object(bus, "/org/openwave/Android", node->interfaces[0], &vtable, agent, NULL, NULL)) {
        g_main_loop_quit(agent->loop);
        return;
    }
    agent->installed = package_installed();
    g_free(agent->state);
    agent->state = g_strdup(!agent->installed ? "not-installed" : manager_running() ? "running" : "stopped");
    g_free(agent->error);
    agent->error = g_strdup("");
    g_timeout_add_seconds(5, poll_package, agent);
    if (agent->installed && start_on_boot() && !quality_assurance_boot() && strcmp(agent->state, "running"))
        run_operation(agent, "start");
}

static void name_lost(GDBusConnection *bus, const char *name, gpointer data)
{
    (void)bus;
    (void)name;
    g_main_loop_quit(((Agent *)data)->loop);
}

int main(void)
{
    if (getuid() || geteuid()) {
        fputs("openwave-android-agent must run as root\n", stderr);
        return 126;
    }
    Agent agent = {0};
    agent.state = g_strdup("not-installed");
    agent.loop = g_main_loop_new(NULL, FALSE);
    const guint owner = g_bus_own_name(G_BUS_TYPE_SYSTEM, "org.openwave.Android", G_BUS_NAME_OWNER_FLAGS_NONE,
                                       bus_acquired, NULL, name_lost, &agent, NULL);
    g_main_loop_run(agent.loop);
    g_bus_unown_name(owner);
    return 1;
}
