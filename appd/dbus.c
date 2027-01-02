#include "appd.h"
#include <OpenWave/OpenWaveXml.h>
#include <OpenWave/OpenWaveIdentity.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    char *app_id; char **arguments; gint64 created; gint64 requested;
    GDBusMethodInvocation *file_call;
    char *file_type;
    gboolean always;
    char *screen;
} Pending;
static void pending_reply(Pending *p, const char *error)
{
    if (!p->file_call) return;
    if (error) g_dbus_method_invocation_return_dbus_error(p->file_call, "org.openwave.Applications.Error", error);
    else g_dbus_method_invocation_return_value(p->file_call, NULL);
    g_clear_object(&p->file_call);
}
static void pending_free(gpointer data)
{
    Pending *p = data; pending_reply(p, "File opening was cancelled or timed out"); g_free(p->file_type); g_free(p->screen); g_free(p->app_id); g_strfreev(p->arguments); g_free(p);
}

gboolean appd_credentials(Manager *m, const char *sender, guint *uid, guint *pid)
{
    GVariant *reply = g_dbus_connection_call_sync(m->bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "GetConnectionCredentials", g_variant_new("(s)", sender),
        G_VARIANT_TYPE("(a{sv})"), 0, 1000, NULL, NULL);
    if (!reply) return FALSE;
    GVariant *credentials = g_variant_get_child_value(reply, 0);
    gboolean okay = g_variant_lookup(credentials, "UnixUserID", "u", uid)
        && g_variant_lookup(credentials, "ProcessID", "u", pid);
    g_variant_unref(credentials); g_variant_unref(reply); return okay;
}
static void failure(GDBusMethodInvocation *call, const char *message)
{
    g_warning("appd: method=%s rejected: %s", g_dbus_method_invocation_get_method_name(call), message);
    g_dbus_method_invocation_return_dbus_error(call, "org.openwave.Applications.Error", message);
}
/* openwave-launch is for the user's own session: shells, terminals and scripts. Applications have accounts of their own. */
static gboolean session_launch(Manager *m, guint uid, guint pid, const char *member)
{
    if (uid != m->uid || strcmp(member, "Launch")) return FALSE;
    char *path = g_strdup_printf("/proc/%u/exe", pid);
    char *exe = g_file_read_link(path, NULL); g_free(path);
    gboolean launcher = !g_strcmp0(exe, "/System/Services/openwave-launch");
    g_free(exe); return launcher;
}
static void method(GDBusConnection *connection, const char *sender, const char *path,
    const char *interface, const char *member, GVariant *parameters, GDBusMethodInvocation *call, gpointer data);

typedef struct {
    Manager *manager;
    char *app_id, *sender, *path, *interface, *member, *ticket;
    char *launch_id; gint64 launch_requested; gint64 asked;
    GDBusConnection *connection;
    GVariant *parameters;
    GDBusMethodInvocation *call;
} HeldLaunch;

static void start_now(Manager *m, const char *ticket, GDBusMethodInvocation *call);

static void resume_launch(HeldLaunch *gate)
{
    if (gate->ticket) {
        Pending *p = g_hash_table_lookup(gate->manager->pending, gate->ticket);
        if (p) p->created = g_get_monotonic_time();
    }
    appd_trace_context(gate->manager, gate->launch_id, gate->launch_requested);
    if (gate->call) method(gate->connection, gate->sender, gate->path, gate->interface, gate->member, gate->parameters, gate->call, gate->manager);
    else start_now(gate->manager, gate->ticket, NULL);
    appd_trace_context(gate->manager, NULL, 0);
    g_clear_object(&gate->connection); g_clear_object(&gate->call); g_clear_pointer(&gate->parameters, g_variant_unref);
    g_free(gate->app_id); g_free(gate->sender); g_free(gate->path); g_free(gate->interface); g_free(gate->member); g_free(gate->ticket);
    g_free(gate->launch_id); g_free(gate);
}

static HeldLaunch *hold_launch(Manager *m, App *app, const char *ticket, gint64 longest, GDBusConnection *connection, const char *sender,
    const char *path, const char *interface, const char *member, GVariant *parameters, GDBusMethodInvocation *call)
{
    HeldLaunch *gate = g_new0(HeldLaunch, 1);
    gate->manager = m; gate->app_id = g_strdup(app->id); gate->sender = g_strdup(sender); gate->path = g_strdup(path);
    gate->interface = g_strdup(interface); gate->member = g_strdup(member); gate->ticket = g_strdup(ticket);
    if (call) { gate->connection = g_object_ref(connection); gate->parameters = g_variant_ref(parameters); gate->call = g_object_ref(call); }
    gate->launch_id = g_strdup(ticket ? ticket : m->launch_id); gate->launch_requested = m->launch_requested;
    gate->asked = g_get_monotonic_time();
    if (ticket) {
        Pending *p = g_hash_table_lookup(m->pending, ticket);
        if (p) p->created = g_get_monotonic_time() + longest * G_TIME_SPAN_SECOND;
    }
    return gate;
}

/* An application that is opened again while it still ends starts as soon as it has ended. */
static gboolean ending_gate(Manager *m, App *app, const char *ticket, GDBusConnection *connection, const char *sender, const char *path,
    const char *interface, const char *member, GVariant *parameters, GDBusMethodInvocation *call)
{
    Instance *instance = app && !m->quitting ? appd_instance(m, app) : NULL;
    if (!instance || !instance->stopping) return FALSE;
    HeldLaunch *gate = hold_launch(m, app, ticket, 30, connection, sender, path, interface, member, parameters, call);
    appd_trace(1, "app.launch.gate", gate->launch_id, app->id, "ending", "waiting", 0, (guint)instance->pid, "Waiting for the previous process to end");
    if (!m->held) m->held = g_ptr_array_new();
    g_ptr_array_add(m->held, gate);
    return TRUE;
}

void appd_application_ended(Manager *m, const char *id)
{
    for (guint i = 0; m->held && i < m->held->len;) {
        HeldLaunch *gate = g_ptr_array_index(m->held, i);
        if (strcmp(gate->app_id, id)) { ++i; continue; }
        g_ptr_array_remove_index(m->held, i);
        resume_launch(gate);
        i = 0;
        App *app = appd_lookup(m, id);
        Instance *instance = app ? appd_instance(m, app) : NULL;
        if (instance && instance->stopping) return;
    }
}

static void library_decided(GObject *source, GAsyncResult *result, gpointer data)
{
    HeldLaunch *gate = data;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    const char *state = "denied";
    if (reply) g_variant_get(reply, "(&s)", &state);
    App *app = appd_lookup(gate->manager, gate->app_id);
    if (app) { app->library_decided = TRUE; app->library_granted = !strcmp(state, "granted"); }
    g_message("appd: library access for %s %s", gate->app_id, state);
    appd_trace(reply ? 1 : 3, "app.launch.gate", gate->launch_id, gate->app_id, "permission", reply ? state : "unavailable",
        gate->asked, 0, "Library access decided");
    if (reply) g_variant_unref(reply);
    Manager *m = gate->manager;
    g_autofree char *id = g_strdup(gate->app_id);
    resume_launch(gate);
    app = appd_lookup(m, id);
    if (app) { app->library_decided = FALSE; app->library_granted = FALSE; }
}

/* Without a call it is appd itself that starts the application, and it goes on with start_now. */
static gboolean library_gate(Manager *m, App *app, const char *ticket, GDBusConnection *connection, const char *sender, const char *path,
    const char *interface, const char *member, GVariant *parameters, GDBusMethodInvocation *call)
{
    if (!app || app->android || app->settings_link || appd_trusted_app(app) || app->library_decided || !app->permissions
        || !g_strv_contains((const char *const *)app->permissions, "files.library")) return FALSE;
    char *owner = openwave_service_owner(m->bus, "org.openwave.Permissions", "/run/openwave/permissiond.pid", NULL);
    if (!owner) { app->library_decided = TRUE; app->library_granted = FALSE; return FALSE; }
    HeldLaunch *gate = hold_launch(m, app, ticket, 130, connection, sender, path, interface, member, parameters, call);
    appd_trace(1, "app.launch.gate", gate->launch_id, app->id, "permission", "asking", 0, 0, "Asking for library access");
    g_dbus_connection_call(m->bus, owner, "/org/openwave/Permissions", "org.openwave.Permissions1", "AuthorizeLaunch",
        g_variant_new("(ss)", app->id, "files.library"), G_VARIANT_TYPE("(s)"), G_DBUS_CALL_FLAGS_NONE, 130000, NULL, library_decided, gate);
    g_free(owner);
    return TRUE;
}

static void cancel_pending(Manager *m, const char *id)
{
    GHashTableIter iter; gpointer value;
    g_hash_table_iter_init(&iter, m->pending);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        Pending *p = value;
        if (!strcmp(p->app_id, id)) {
            g_hash_table_iter_remove(&iter);
            appd_emit(m, "OperationFailed", g_variant_new("(ss)", id, "The pending application launch was cancelled"));
        }
    }
}

static gboolean start_pending(Manager *m, const char *ticket, Pending *p, guint *process, GError **error)
{
    App *app = appd_lookup(m, p->app_id);
    gboolean launched = FALSE; GError *failed = NULL;
    if (app && p->file_type) {
        GVariant *resolved = appd_resolve_file(m, p->arguments[0], &failed);
        if (resolved) {
            const char *type; g_variant_get_child(resolved, 0, "&s", &type);
            if (strcmp(type, p->file_type) || !appd_handler_valid(m, type, app->id))
                g_set_error_literal(&failed, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "File type or handler changed before opening");
            else launched = appd_launch_file(m, app, p->arguments[0], &failed);
            g_variant_ref_sink(resolved); g_variant_unref(resolved);
        }
    } else if (app && app->android && p->screen) {
        launched = appd_android_open_screen(m, app, p->screen, &failed);
    } else if (app && app->android) {
        launched = p->arguments && p->arguments[0] ? appd_android_launch_uri(m, app, p->arguments[0], &failed)
                                                   : appd_android_launch(m, app, &failed);
    } else if (app) launched = appd_launch(m, app, p->arguments, &failed);
    if (!launched && !failed)
        g_set_error_literal(&failed, G_IO_ERROR, G_IO_ERROR_FAILED, app ? "Launch failed" : "Application is no longer installed");
    if (app && app->android)
        appd_trace(launched ? 1 : 4, launched ? "app.launch.android" : "app.launch.failed", ticket, app->id, "android",
            launched ? "started" : "failed", p->requested, 0, launched ? "Android activity requested" : failed->message);
    else if (!launched)
        appd_trace(4, "app.launch.failed", ticket, p->app_id, "launch", "failed", p->requested, 0, failed->message);
    if (!launched) { pending_reply(p, failed->message); g_propagate_error(error, failed); return FALSE; }
    if (p->file_call) {
        if (p->always && !appd_set_file_default(m, p->file_type, app->id, &failed)) {
            pending_reply(p, failed ? failed->message : "Opened once, but the default could not be saved"); g_clear_error(&failed);
        } else pending_reply(p, NULL);
    }
    Instance *instance = app->android ? NULL : appd_instance(m, appd_launch_target(m, app));
    *process = instance ? instance->pid : 0;
    return TRUE;
}

/* No shell has registered, so there is no opening animation to wait for. */
static void start_now(Manager *m, const char *ticket, GDBusMethodInvocation *call)
{
    Pending *p = g_hash_table_lookup(m->pending, ticket);
    if (!p) return;
    g_autofree char *id = g_strdup(ticket);
    App *app = appd_lookup(m, p->app_id);
    guint process = 0; GError *error = NULL;
    appd_trace_context(m, id, p->requested);
    App *target = app ? appd_launch_target(m, app) : NULL;
    if (ending_gate(m, target, id, NULL, NULL, NULL, NULL, NULL, NULL, NULL)
        || library_gate(m, target, id, NULL, NULL, NULL, NULL, NULL, NULL, NULL)) {
        if (call) g_dbus_method_invocation_return_value(call, g_variant_new("(u)", 0));
        appd_trace_context(m, NULL, 0); return;
    }
    if (start_pending(m, id, p, &process, &error)) {
        if (call) g_dbus_method_invocation_return_value(call, g_variant_new("(u)", process));
    } else {
        appd_emit(m, "OperationFailed", g_variant_new("(ss)", p->app_id, error->message));
        if (call) failure(call, error->message);
        g_clear_error(&error);
    }
    appd_trace_context(m, NULL, 0);
    g_hash_table_remove(m->pending, id);
}

/* Another shell passes a file on the command line. The application gets a copy of it, as it does from Files.
 * Only for the session itself: an application must not be able to hand the user's files to another one. */
static char *session_file(Manager *m, App *app, char **arguments)
{
    if (app->android || app->linux_app || appd_trusted_app(app) || !arguments || !arguments[0] || arguments[1] || arguments[0][0] != '/')
        return NULL;
    GVariant *resolved = appd_resolve_file(m, arguments[0], NULL);
    if (!resolved) return NULL;
    g_variant_ref_sink(resolved);
    const char *type; g_variant_get_child(resolved, 0, "&s", &type);
    char *result = appd_handler_valid(m, type, app->id) ? g_strdup(type) : NULL;
    g_variant_unref(resolved);
    return result;
}

/* A registered shell shows one opening at a time. Without one, only the same application has to wait for itself. */
static gboolean launch_busy(Manager *m, const char *id)
{
    if (m->renderer) return g_hash_table_size(m->pending) > 0;
    GHashTableIter iter; gpointer value;
    g_hash_table_iter_init(&iter, m->pending);
    while (g_hash_table_iter_next(&iter, NULL, &value))
        if (!strcmp(((Pending *)value)->app_id, id)) return TRUE;
    return FALSE;
}

static void request_launch(Manager *m, Pending *p, const char *status, const char *message, GDBusMethodInvocation *call)
{
    char *ticket = g_uuid_string_random();
    p->created = g_get_monotonic_time(); p->requested = p->created;
    g_hash_table_insert(m->pending, ticket, p);
    appd_trace(1, "app.launch.request", ticket, p->app_id, m->renderer ? "handoff" : "request", status, 0, 0, message);
    if (!m->renderer) { start_now(m, ticket, call); return; }
    const char *const none[] = {NULL};
    g_dbus_connection_emit_signal(m->bus, m->renderer, APPD_PATH, APPD_INTERFACE, "LaunchRequested",
        g_variant_new("(ss^as)", ticket, p->app_id, p->arguments ? (const char *const *)p->arguments : none), NULL);
    if (call) g_dbus_method_invocation_return_value(call, g_variant_new("(u)", 0));
}

static void open_android_settings(Manager *m, const char *id, const char *page, GDBusMethodInvocation *call)
{
    App *app = appd_lookup(m, id);
    if (!app || !app->android) { failure(call, "Not an Android application"); return; }
    if (strcmp(page, "settings") && strcmp(page, "permissions")) { failure(call, "Unknown Android settings page"); return; }
    App *target = appd_lookup(m, APPD_ANDROID_PREFIX "com.android.settings");
    if (!target) { failure(call, "Android Settings is not available. Start Android once and try again."); return; }
    if (!m->ready || m->quitting) { failure(call, "The Wayland session is not ready"); return; }
    if (launch_busy(m, target->id)) { failure(call, "An application launch handoff is already pending"); return; }
    Pending *p = g_new0(Pending, 1);
    p->app_id = g_strdup(target->id);
    p->screen = !strcmp(page, "settings") ? g_strdup("settings") : g_strconcat("app/", app->package, NULL);
    g_dbus_method_invocation_return_value(call, NULL);
    request_launch(m, p, "requested", "Android settings requested", NULL);
}

static void method(GDBusConnection *connection, const char *sender, const char *path,
    const char *interface, const char *member, GVariant *parameters, GDBusMethodInvocation *call, gpointer data)
{
    (void)connection; (void)path; (void)interface;
    Manager *m = data; guint uid = 0, pid = 0;
    if (!appd_credentials(m, sender, &uid, &pid)) {
        failure(call, "Application session credentials are required"); return;
    }
    Instance *caller = appd_caller(m, uid, pid);
    if (!strcmp(member, "UninstallWebApp") || !strcmp(member, "UninstallApplication")) {
        const char *id; g_variant_get(parameters, "(&s)", &id);
        appd_uninstall_application(m, caller, pid, openwave_current_shell(uid, pid), id, call); return;
    }
    if (!strcmp(member, "UpdateWebAppIcon")) {
        GVariant *bytes; gsize size; GError *error = NULL;
        g_variant_get(parameters, "(@ay)", &bytes);
        const guint8 *icon = g_variant_get_fixed_array(bytes, &size, 1);
        if (appd_update_webapp_icon(m, caller, pid, icon, size, &error))
            g_dbus_method_invocation_return_value(call, NULL);
        else { failure(call, error ? error->message : "Could not update website icon"); g_clear_error(&error); }
        g_variant_unref(bytes); return;
    }
    if (!strcmp(member, "CreateWebApp") || !strcmp(member, "CreateWebAppWithIcon")) {
        const char *name, *url; GError *error = NULL;
        GVariant *bytes = NULL; gsize size = 0; const guint8 *icon = NULL;
        if (!strcmp(member, "CreateWebAppWithIcon")) {
            g_variant_get(parameters, "(&s&s@ay)", &name, &url, &bytes);
            icon = g_variant_get_fixed_array(bytes, &size, 1);
        } else g_variant_get(parameters, "(&s&s)", &name, &url);
        char *id = appd_create_webapp(m, caller, pid, name, url, icon, size, &error);
        if (bytes) g_variant_unref(bytes);
        if (id) { g_dbus_method_invocation_return_value(call, g_variant_new("(s)", id)); g_free(id); }
        else { failure(call, error ? error->message : "Could not create web app"); g_clear_error(&error); }
        return;
    }
    gboolean privileged = openwave_current_shell(uid, pid)
        || openwave_supervised_process(uid, pid, "/run/openwave/permissiond.pid");
    if (!strcmp(member, "ResolveCaller") || !strcmp(member, "ResolveProcess") || !strcmp(member, "GetOwnIdentity")) {
        guint target_uid = uid, target_pid = pid;
        if (strcmp(member, "GetOwnIdentity")) {
            if (!privileged && !openwave_supervised_session_process(uid, pid, "/run/openwave/portal.pid")
                && !openwave_supervised_session_process(uid, pid, "/run/openwave/promptd.pid")
                && !openwave_supervised_process(uid, pid, "/run/openwave/powerd.pid")
                && !openwave_supervised_process(uid, pid, "/run/openwave/connectivityd.pid")
                && !openwave_supervised_process(uid, pid, "/run/openwave/half.pid")
                && !openwave_supervised_session_process(uid, pid, "/run/openwave/camerad.pid")
                && !openwave_supervised_session_process(uid, pid, "/run/openwave/contactsd.pid")
                && !openwave_supervised_session_process(uid, pid, "/run/openwave/wallpaper.pid")) {
                failure(call, "Only supervised identity consumers may resolve other applications"); return;
            }
            if (!strcmp(member, "ResolveCaller")) {
                const char *unique; g_variant_get(parameters, "(&s)", &unique);
                if (unique[0] != ':' || !appd_credentials(m, unique, &target_uid, &target_pid)) {
                    failure(call, "Caller connection is no longer present"); return;
                }
            } else g_variant_get(parameters, "(uu)", &target_uid, &target_pid);
        }
        Instance *target = appd_caller(m, target_uid, target_pid);
        if (!target) { failure(call, "Process is not a live managed application"); return; }
        g_dbus_method_invocation_return_value(call, g_variant_new("(@a{sv})", appd_identity(m, target, target_pid))); return;
    }
    if (!strcmp(member, "GetSessionIdentity")) {
        if (!openwave_supervised_process(uid, pid, "/run/openwave/permissiond.pid")) {
            failure(call, "Only permissiond may read the session identity"); return;
        }
        g_dbus_method_invocation_return_value(call, g_variant_new("(us)", m->uid, m->session)); return;
    }
    if (!strcmp(member, "RevokeAccess")) {
        if (!openwave_supervised_process(uid, pid, "/run/openwave/permissiond.pid")) {
            failure(call, "Only permissiond may revoke application access"); return;
        }
        const char *id; g_variant_get(parameters, "(&s)", &id);
        App *app = g_hash_table_lookup(m->apps, id);
        if (app && !appd_trusted_app(app)) appd_revoke(m, app);
        g_dbus_method_invocation_return_value(call, NULL); return;
    }
    /* permissiond can ask about an application before it runs, and promptd checks here that it exists. */
    gboolean prompt = !strcmp(member, "GetApplicationInfo")
        && openwave_supervised_session_process(uid, pid, "/run/openwave/promptd.pid");
    if (!caller && !privileged && !prompt && uid != 0 && !session_launch(m, uid, pid, member)) { failure(call, "A managed application or privileged system process is required"); return; }
    gboolean renderer = m->renderer && !strcmp(m->renderer, sender) && pid == m->renderer_pid;
    gboolean association_editor = caller && uid == m->uid
        && (!strcmp(caller->app->id, "com.openwave.settings") || !strcmp(caller->app->id, "com.openwave.files"))
        && appd_trusted_app(caller->app) && appd_validate_bundle(caller->app, NULL);
    if (!strcmp(member, "ForceStopApplication") || !strcmp(member, "ClearApplicationStorage")
        || !strcmp(member, "OpenAndroidSettings")) {
        if (!association_editor || strcmp(caller->app->id, "com.openwave.settings")) {
            failure(call, "Only verified Settings may manage other applications"); return;
        }
        const char *id, *argument = "stop";
        if (!strcmp(member, "ForceStopApplication")) g_variant_get(parameters, "(&s)", &id);
        else g_variant_get(parameters, "(&s&s)", &id, &argument);
        if (!strcmp(member, "OpenAndroidSettings")) { open_android_settings(m, id, argument, call); return; }
        if (!strcmp(member, "ClearApplicationStorage") && !strcmp(argument, "stop")) { failure(call, "Unknown storage scope"); return; }
        cancel_pending(m, id);
        appd_application_action(m, id, argument, call);
        return;
    }
    if (!strcmp(member, "TrashFiles") || !strcmp(member, "RestoreTrashed")) {
        appd_trash_dispatch(m, uid == (caller ? caller->uid : 0) ? caller : NULL, sender, member, parameters, call); return;
    }
    if (!strcmp(member, "ResolveFile") || !strcmp(member, "OpenFile")) {
        if (!association_editor) { failure(call, "Only verified Files or Settings may open shared files"); return; }
        const char *file, *handler = ""; gboolean always = FALSE;
        if (!strcmp(member, "OpenFile")) g_variant_get(parameters, "(&s&sb)", &file, &handler, &always);
        else g_variant_get(parameters, "(&s)", &file);
        GError *error = NULL;
        GVariant *resolved = appd_resolve_file(m, file, &error);
        if (!resolved) { failure(call, error ? error->message : "Cannot resolve file"); g_clear_error(&error); return; }
        if (!strcmp(member, "ResolveFile")) { g_dbus_method_invocation_return_value(call, resolved); return; }
        g_variant_ref_sink(resolved);
        const char *type, *chosen; GVariant *ids;
        g_variant_get(resolved, "(&s&s@as)", &type, &chosen, &ids);
        if (!*handler) handler = chosen;
        App *app = g_hash_table_lookup(m->apps, handler);
        if (!app || !appd_handler_valid(m, type, handler))
            failure(call, "No compatible application selected; package installation requires its separate authorization interface");
        else if (!m->ready || m->quitting || launch_busy(m, handler))
            failure(call, "The visual launch service is not ready or is busy");
        else {
            Pending *p = g_new0(Pending, 1);
            p->app_id = g_strdup(handler); p->arguments = g_new0(char *, 2); p->arguments[0] = g_strdup(file);
            p->always = always; p->file_type = g_strdup(type);
            p->file_call = g_object_ref(call);
            request_launch(m, p, "file", "File open requested", NULL);
        }
        g_variant_unref(ids); g_variant_unref(resolved); return;
    }
    if (!strcmp(member, "SetPreferenceBool") || !strcmp(member, "SetPreferenceString")
        || !strcmp(member, "SetPreferenceList") || !strcmp(member, "ResetPreferenceGroup")) {
        gboolean settings = caller && uid == m->uid && !strcmp(caller->app->id, "com.openwave.settings")
            && appd_trusted_app(caller->app) && appd_validate_bundle(caller->app, NULL);
        if (!settings) { failure(call, "Only the verified Settings application may change preferences"); return; }
        AppdPreferenceChange change = {0};
        const char *key = NULL, *text = NULL; gboolean flag = FALSE; char **items = NULL;
        if (!strcmp(member, "SetPreferenceBool")) { change.kind = APPD_PREFERENCE_BOOL; g_variant_get(parameters, "(&sb)", &key, &flag); }
        else if (!strcmp(member, "SetPreferenceString")) { change.kind = APPD_PREFERENCE_STRING; g_variant_get(parameters, "(&s&s)", &key, &text); }
        else if (!strcmp(member, "SetPreferenceList")) { change.kind = APPD_PREFERENCE_LIST; g_variant_get(parameters, "(&s^as)", &key, &items); }
        else { change.kind = APPD_PREFERENCE_RESET; g_variant_get(parameters, "(&s)", &key); }
        change.key = key; change.boolean = flag; change.string = text; change.list = (const char *const *)items;
        GError *error = NULL;
        gboolean saved = appd_preferences_store(m, &change, &error);
        g_strfreev(items);
        if (!saved) { failure(call, error ? error->message : "The preference could not be saved"); g_clear_error(&error); return; }
        g_dbus_method_invocation_return_value(call, NULL); return;
    }
    if (!strcmp(member, "ListDefaultCategories")) {
        g_dbus_method_invocation_return_value(call, appd_default_categories(m)); return;
    }
    if (!strcmp(member, "GetDefaultApplication") || !strcmp(member, "GetDefaultFileHandler")) {
        const char *name; GError *error = NULL; g_variant_get(parameters, "(&s)", &name);
        GVariant *result = !strcmp(member, "GetDefaultApplication") ? appd_get_default_category(m, name, &error) : appd_default_file_handler(m, name, &error);
        if (!result) { failure(call, error ? error->message : "Unknown default"); g_clear_error(&error); return; }
        g_dbus_method_invocation_return_value(call, result); return;
    }
    if (!strcmp(member, "SetDefaultApplication") || !strcmp(member, "SetDefaultFileHandler")) {
        if (!association_editor) { failure(call, "Only verified Files or Settings may change default applications"); return; }
        const char *name, *handler; GError *error = NULL; g_variant_get(parameters, "(&s&s)", &name, &handler);
        gboolean saved = !strcmp(member, "SetDefaultApplication") ? appd_set_default_category(m, name, handler, &error) : appd_set_file_default(m, name, handler, &error);
        if (!saved) { failure(call, error ? error->message : "The default application could not be saved"); g_clear_error(&error); return; }
        g_dbus_method_invocation_return_value(call, NULL); return;
    }
    if (!strcmp(member, "ClearDefaultFileHandler")) {
        if (!association_editor) { failure(call, "Only verified Files or Settings may clear default applications"); return; }
        const char *name; GError *error = NULL; g_variant_get(parameters, "(&s)", &name);
        if (!appd_clear_file_default(m, name, &error)) { failure(call, error ? error->message : "The default could not be cleared"); g_clear_error(&error); return; }
        g_dbus_method_invocation_return_value(call, NULL); return;
    }
    if (!strcmp(member, "GetSupportedFileTypes")) {
        const char *name; GError *error = NULL; g_variant_get(parameters, "(&s)", &name);
        GVariant *result = appd_supported_types(m, name, &error);
        if (!result) { failure(call, error ? error->message : "Application is not installed"); g_clear_error(&error); return; }
        g_dbus_method_invocation_return_value(call, result); return;
    }
    if (!strcmp(member, "ResolveUri")) {
        const char *uri; GError *error = NULL; g_variant_get(parameters, "(&s)", &uri);
        GVariant *result = appd_resolve_uri(m, uri, &error);
        if (!result) { failure(call, error ? error->message : "Cannot resolve URI"); g_clear_error(&error); return; }
        g_dbus_method_invocation_return_value(call, result); return;
    }
    if (!strcmp(member, "ClearApplicationDefaults")) {
        if (!association_editor) { failure(call, "Only verified Files or Settings may clear defaults"); return; }
        const char *id; g_variant_get(parameters, "(&s)", &id); GError *error = NULL;
        if (!appd_clear_file_defaults(m, id, &error)) { failure(call, error ? error->message : "Cannot clear defaults"); g_clear_error(&error); }
        else g_dbus_method_invocation_return_value(call, NULL);
        return;
    }
    if (!strcmp(member, "ClearFileDefaults")) {
        if (!association_editor) { failure(call, "Only verified Files or Settings may clear defaults"); return; }
        const char *id; g_variant_get(parameters, "(&s)", &id); GError *error = NULL;
        if (!appd_clear_file_defaults(m, id, &error)) { failure(call, error->message); g_clear_error(&error); }
        else g_dbus_method_invocation_return_value(call, NULL);
        return;
    }
    if (!strcmp(member, "GetApplicationStorage")) {
        if (!association_editor) { failure(call, "Only verified Files or Settings may query storage"); return; }
        const char *id; g_variant_get(parameters, "(&s)", &id);
        App *app = appd_lookup(m, id);
        if (!app) failure(call, "Application is not installed");
        else g_dbus_method_invocation_return_value(call, appd_storage_info(m, app));
        return;
    }
    if (!strcmp(member, "GetFileAssociations")) {
        g_dbus_method_invocation_return_value(call, appd_file_associations(m)); return;
    }
    if (!strcmp(member, "SetFileDefault")) {
        if (!association_editor) { failure(call, "Only verified Files or Settings may change file defaults"); return; }
        const char *extension, *handler; GError *error = NULL;
        g_variant_get(parameters, "(&s&s)", &extension, &handler);
        if (!appd_set_file_default(m, extension, handler, &error)) {
            failure(call, error ? error->message : "The default application could not be saved"); g_clear_error(&error); return;
        }
        g_dbus_method_invocation_return_value(call, NULL); return;
    }
    if (!strcmp(member, "RegisterShell")) {
        if (!openwave_current_shell(uid, pid)) { failure(call, "Only the current shell may register"); return; }
        if (m->renderer && !renderer) appd_renderer_lost(m);
        if (!m->renderer) { m->renderer = g_strdup(sender); m->shell_pid = 0; m->ready = FALSE; }
        m->renderer_pid = pid;
        g_message("appd: renderer authenticated sender=%s uid=%u pid=%u", sender, uid, pid);
        g_dbus_method_invocation_return_value(call, NULL); return;
    }
    if (!strcmp(member, "SendAndroidInput")) {
        if (!renderer) { g_dbus_method_invocation_return_dbus_error(call, "org.openwave.Applications.Error",
            "Only the registered compositor can type into Android"); return; }
        const char *action, *value;
        g_variant_get(parameters, "(&s&s)", &action, &value);
        if (!appd_android_input(m, action, value)) {
            g_dbus_method_invocation_return_dbus_error(call, "org.openwave.Applications.Error",
                "Android is not accepting keyboard input"); return;
        }
        g_dbus_method_invocation_return_value(call, NULL); return;
    }
    if (!strcmp(member, "SetApplicationsOnScreen")) {
        if (!renderer) { failure(call, "Only the registered compositor can tell what is on the screen"); return; }
        g_auto(GStrv) ids = NULL;
        g_variant_get(parameters, "(^as)", &ids);
        appd_set_on_screen(m, ids);
        g_dbus_method_invocation_return_value(call, NULL); return;
    }
    if (!strcmp(member, "ShowApplicationDetails")) {
        if (!renderer) { failure(call, "Only the registered compositor can ask Settings to show an application"); return; }
        const char *id; g_variant_get(parameters, "(&s)", &id);
        if (!appd_lookup(m, id)) { failure(call, "Application is not installed"); return; }
        g_free(m->details_request); m->details_request = g_strdup(id); m->details_time = g_get_monotonic_time();
        appd_emit(m, "ApplicationDetailsRequested", g_variant_new("(s)", id));
        g_dbus_method_invocation_return_value(call, NULL); return;
    }
    if (!strcmp(member, "TakeApplicationDetailsRequest")) {
        if (!caller || strcmp(caller->app->id, "com.openwave.settings") || !appd_validate_bundle(caller->app, NULL)) {
            failure(call, "Only Settings may take the application details request"); return;
        }
        const gboolean fresh = m->details_request && g_get_monotonic_time() - m->details_time < 30 * G_TIME_SPAN_SECOND;
        char *id = fresh ? m->details_request : NULL;
        g_dbus_method_invocation_return_value(call, g_variant_new("(s)", id ? id : ""));
        g_free(m->details_request); m->details_request = NULL; return;
    }
    if (!strcmp(member, "SetSessionReady")) {
        if (!renderer) { failure(call, "Only the registered compositor can announce readiness"); return; }
        gboolean ready; g_variant_get(parameters, "(b)", &ready);
        if (ready) {
            char *socket = g_build_filename(m->runtime, appd_wayland_socket(), NULL); struct stat st;
            ready = lstat(socket, &st) == 0 && S_ISSOCK(st.st_mode) && st.st_uid == m->uid;
            g_free(socket);
        }
        if (ready) ready = appd_publish_sockets(m);
        m->ready = ready;
        g_message("appd: session-ready=%s runtime=%s renderer-pid=%u", ready ? "true" : "false", m->runtime, m->renderer_pid);
        g_dbus_method_invocation_return_value(call, g_variant_new("(b)", ready)); return;
    }
    if (!strcmp(member, "ListApplications") || !strcmp(member, "GetRunningApplications")) {
        GVariantBuilder list; g_variant_builder_init(&list, G_VARIANT_TYPE("aa{sv}"));
        if (!strcmp(member, "ListApplications")) {
            GHashTableIter iter; gpointer value; g_hash_table_iter_init(&iter, m->apps);
            while (g_hash_table_iter_next(&iter, NULL, &value)) g_variant_builder_add_value(&list, appd_info(m, value, NULL));
            if (m->android_apps) {
                g_hash_table_iter_init(&iter, m->android_apps);
                while (g_hash_table_iter_next(&iter, NULL, &value)) g_variant_builder_add_value(&list, appd_info(m, value, NULL));
            }
        } else for (guint i = 0; i < m->instances->len; ++i) {
            Instance *instance = g_ptr_array_index(m->instances, i);
            g_variant_builder_add_value(&list, appd_info(m, instance->app, instance));
        }
        g_dbus_method_invocation_return_value(call, g_variant_new("(aa{sv})", &list)); return;
    }
    if (!strcmp(member, "CommitLaunch") || !strcmp(member, "CancelLaunch")) {
        const char *ticket; g_variant_get(parameters, "(&s)", &ticket);
        if (!renderer) { failure(call, "Only the compositor can complete a visual launch handoff"); return; }
        Pending *p = g_hash_table_lookup(m->pending, ticket);
        if (!p) { failure(call, "This launch request has expired"); return; }
        App *app = appd_lookup(m, p->app_id);
        guint process = 0;
        gboolean redispatched = m->launch_id && !strcmp(m->launch_id, ticket);
        if (!redispatched) {
            if (!strcmp(member, "CommitLaunch"))
                appd_trace(1, "app.launch.commit", ticket, p->app_id, "commit", "accepted", p->requested, 0, "Compositor committed the launch");
            else appd_trace(1, "app.launch.cancel", ticket, p->app_id, "commit", "cancelled", p->requested, 0, "Compositor cancelled the launch");
        }
        appd_trace_context(m, ticket, p->requested);
        App *target = app && !strcmp(member, "CommitLaunch") ? appd_launch_target(m, app) : NULL;
        if (target && (ending_gate(m, target, ticket, connection, sender, path, interface, member, parameters, call)
            || library_gate(m, target, ticket, connection, sender, path, interface, member, parameters, call))) {
            appd_trace_context(m, NULL, 0); return;
        }
        if (!strcmp(member, "CommitLaunch")) {
            GError *error = NULL;
            if (!start_pending(m, ticket, p, &process, &error)) {
                failure(call, error->message); g_clear_error(&error);
                appd_trace_context(m, NULL, 0);
                g_hash_table_remove(m->pending, ticket); return;
            }
        }
        appd_trace_context(m, NULL, 0);
        g_hash_table_remove(m->pending, ticket);
        if (!strcmp(member, "CommitLaunch")) g_dbus_method_invocation_return_value(call, g_variant_new("(u)", process));
        else g_dbus_method_invocation_return_value(call, NULL);
        return;
    }
    const char *id; char **arguments = NULL;
    if (!strcmp(member, "Launch")) g_variant_get(parameters, "(&s^as)", &id, &arguments);
    else g_variant_get(parameters, "(&s)", &id);
    App *app = appd_lookup(m, id);
    if (!app) { failure(call, "Application is not installed"); g_strfreev(arguments); return; }
    if (!strcmp(member, "GetApplicationInfo")) {
        g_dbus_method_invocation_return_value(call, g_variant_new("(@a{sv})", appd_info(m, app, NULL)));
    } else if (!strcmp(member, "Terminate")) {
        if (!privileged && uid != 0 && (!caller || caller->app != app) && !(caller && appd_trusted_app(caller->app))) {
            failure(call, "Applications may only terminate themselves"); g_strfreev(arguments); return;
        }
        cancel_pending(m, id);
        if (app->android) appd_android_terminate(m, app); else appd_terminate(m, app);
        g_dbus_method_invocation_return_value(call, NULL);
    } else if (!strcmp(member, "Activate") && app->android) {
        GError *error = NULL;
        if (!m->ready || !appd_android_launch(m, app, &error)) failure(call, error ? error->message : "The Wayland session is not ready");
        else g_dbus_method_invocation_return_value(call, NULL);
        g_clear_error(&error);
    } else if (!strcmp(member, "Activate")) {
        Instance *instance = appd_instance(m, app);
        if (!instance || instance->stopping || !m->ready) failure(call, "Application is not running in a ready session");
        else { appd_activate(m, instance, NULL); g_dbus_method_invocation_return_value(call, NULL); }
    } else if (!strcmp(member, "Launch")) {
        GError *error = NULL;
        if (!appd_arguments(app, arguments, &error)) { failure(call, error->message); g_clear_error(&error); }
        else if (!m->ready || m->quitting) failure(call, "The Wayland session is not ready");
        else if (renderer && app->android) {
            char *launch = g_uuid_string_random();
            gint64 requested = g_get_monotonic_time();
            appd_trace(1, "app.launch.request", launch, app->id, "request", "direct", 0, 0, "Compositor requested an Android launch");
            gboolean started = arguments && arguments[0] ? appd_android_launch_uri(m, app, arguments[0], &error)
                                                         : appd_android_launch(m, app, &error);
            appd_trace(started ? 1 : 4, started ? "app.launch.android" : "app.launch.failed", launch, app->id, "android",
                started ? "started" : "failed", requested, 0, started ? "Android activity requested" : error->message);
            g_free(launch);
            if (!started) { failure(call, error->message); g_clear_error(&error); }
            else g_dbus_method_invocation_return_value(call, g_variant_new("(u)", 0));
        } else if (renderer) {
            if (!m->launch_id) {
                char *launch = g_uuid_string_random();
                appd_trace_context(m, launch, g_get_monotonic_time());
                g_free(launch);
                appd_trace(1, "app.launch.request", m->launch_id, app->id, "request", "direct", 0, 0, "Compositor requested a launch");
            }
            App *target = appd_launch_target(m, app);
            if (ending_gate(m, target, NULL, connection, sender, path, interface, member, parameters, call)
                || library_gate(m, target, NULL, connection, sender, path, interface, member, parameters, call)) {
                appd_trace_context(m, NULL, 0); g_strfreev(arguments); return;
            }
            if (!appd_launch(m, app, arguments, &error)) {
                appd_trace(4, "app.launch.failed", m->launch_id, app->id, "launch", "failed", m->launch_requested, 0, error->message);
                failure(call, error->message); g_clear_error(&error);
            }
            else { Instance *instance = appd_instance(m, appd_launch_target(m, app)); g_dbus_method_invocation_return_value(call, g_variant_new("(u)", instance ? instance->pid : 0)); }
            appd_trace_context(m, NULL, 0);
        } else if (launch_busy(m, id)) {
            failure(call, "An application launch handoff is already pending");
        } else {
            Pending *p = g_new0(Pending, 1); p->app_id = g_strdup(id); p->arguments = g_strdupv(arguments);
            if (session_launch(m, uid, pid, member)) p->file_type = session_file(m, app, arguments);
            request_launch(m, p, "requested", m->renderer ? "Launch requested; waiting for the shell" : "Launch requested", call);
        }
    } else failure(call, "Unsupported application operation");
    g_strfreev(arguments);
}
static const GDBusInterfaceVTable vtable = {.method_call = method};

static void owner_changed(GDBusConnection *bus, const char *sender, const char *path,
    const char *interface, const char *signal, GVariant *parameters, gpointer data)
{
    (void)bus; (void)sender; (void)path; (void)interface; (void)signal;
    Manager *m = data; const char *name, *old, *next;
    g_variant_get(parameters, "(&s&s&s)", &name, &old, &next);
    if (m->permission_peer && !strcmp(name, m->permission_peer) && *old && !*next) {
        g_clear_pointer(&m->permission_peer, g_free);
        g_clear_pointer(&m->permission_correlation, g_free);
    }
    if (m->renderer && !strcmp(name, m->renderer) && *old && !*next) appd_renderer_lost(m);
    if (*old && !*next) appd_deploy_peer_gone(m, name);
    if (*old && !*next) appd_trash_peer_gone(name);
}

static gboolean expire_handoffs(gpointer data)
{
    Manager *m = data;
    GHashTableIter iter; gpointer key, value;
    g_hash_table_iter_init(&iter, m->pending);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        Pending *p = value;
        if (g_get_monotonic_time() - p->created > 30 * G_TIME_SPAN_SECOND) {
            appd_trace(3, "app.launch.expired", key, p->app_id, "handoff", "expired", p->requested, 0, "The visual launch handoff timed out");
            appd_emit(m, "OperationFailed", g_variant_new("(ss)", p->app_id, "The visual launch handoff timed out"));
            g_hash_table_iter_remove(&iter);
        }
    }
    return G_SOURCE_CONTINUE;
}

gboolean appd_register_bus(Manager *m, GError **error)
{
    GDBusNodeInfo *node = openwave_xml_load_dbus_interface(APPD_INTERFACE, error);
    if (!node) return FALSE;
    m->registration = g_dbus_connection_register_object(m->bus, APPD_PATH, node->interfaces[0], &vtable, m, NULL, error);
    g_dbus_node_info_unref(node);
    if (!m->registration) return FALSE;
    m->pending = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, pending_free);
    g_timeout_add(500, expire_handoffs, m);
    m->subscription = g_dbus_connection_signal_subscribe(m->bus, "org.freedesktop.DBus",
        "org.freedesktop.DBus", "NameOwnerChanged", "/org/freedesktop/DBus", NULL, 0, owner_changed, m, NULL);
    GVariant *reply = g_dbus_connection_call_sync(m->bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "RequestName", g_variant_new("(su)", APPD_NAME, 4u),
        G_VARIANT_TYPE("(u)"), 0, 1000, NULL, error);
    if (!reply) return FALSE;
    guint result; g_variant_get(reply, "(u)", &result); g_variant_unref(reply);
    if (result != 1) { g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_EXISTS, "Another appd already owns the application service"); return FALSE; }
    return appd_register_services(m, error) && appd_register_deploy(m, error);
}
