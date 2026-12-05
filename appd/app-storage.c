#include "appd.h"
#include "uninstall-storage.h"
#include <string.h>

#define APPD_ERROR "org.openwave.Applications.Error"
#define STOP_POLL_MS 100
#define STOP_POLL_LIMIT 120

typedef enum { ACTION_STOP, ACTION_CACHE, ACTION_DATA } Action;

typedef struct {
    Manager *manager;
    char *id;
    Action action;
    GDBusMethodInvocation *call;
    guint polls;
} Request;

static void finish(Request *request, const char *error)
{
    if (error) g_dbus_method_invocation_return_dbus_error(request->call, APPD_ERROR, error);
    else g_dbus_method_invocation_return_value(request->call, NULL);
    g_object_unref(request->call);
    g_free(request->id);
    g_free(request);
}

static gboolean clear_application(Manager *m, Request *request, GError **error)
{
    char *base = g_build_filename(m->home, ".DataLocation", "Applications", NULL);
    gboolean okay;
    if (request->action == ACTION_CACHE) {
        char *cache = g_build_filename(request->id, "Cache", NULL);
        okay = appd_empty_directory(base, cache, NULL, error);
        g_free(cache);
    } else {
        const char *const keep[] = {"Cache", "Config", "Data", NULL};
        okay = appd_empty_directory(base, request->id, keep, error);
        for (guint i = 0; okay && keep[i]; ++i) {
            char *folder = g_build_filename(request->id, keep[i], NULL);
            okay = appd_empty_directory(base, folder, NULL, error);
            g_free(folder);
        }
    }
    g_free(base);
    return okay;
}

static gboolean wait_for_stop(gpointer data)
{
    Request *request = data;
    Manager *m = request->manager;
    App *app = appd_lookup(m, request->id);
    if (!app) { finish(request, "Application is no longer installed"); return G_SOURCE_REMOVE; }
    if (appd_instance(m, app)) {
        if (++request->polls < STOP_POLL_LIMIT) return G_SOURCE_CONTINUE;
        finish(request, "The application did not stop");
        return G_SOURCE_REMOVE;
    }
    GError *error = NULL;
    if (request->action != ACTION_STOP && !clear_application(m, request, &error)) finish(request, error->message);
    else finish(request, NULL);
    g_clear_error(&error);
    return G_SOURCE_REMOVE;
}

static void android_cleared(GObject *source, GAsyncResult *result, gpointer data)
{
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (reply) g_variant_unref(reply);
    if (error) g_message("appd: Android storage clear failed: %s", error->message);
    finish(data, error ? "Android storage could not be cleared" : NULL);
    g_clear_error(&error);
}

static void android_stopped(Manager *m, gpointer data)
{
    Request *request = data;
    App *app = appd_lookup(m, request->id);
    if (!app || !app->android) { finish(request, "Application is no longer installed"); return; }
    if (request->action == ACTION_STOP) { finish(request, NULL); return; }
    g_dbus_connection_call(m->bus, "org.openwave.Android", "/org/openwave/Android", "org.openwave.Android1",
        "ClearAppStorage", g_variant_new("(ss)", app->package, request->action == ACTION_DATA ? "data" : "cache"),
        NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, 120000, NULL, android_cleared, request);
}

static gboolean manageable(App *app)
{
    return !app->settings_link && !app->linux_app && !app->removing
        && strcmp(app->id, "com.openwave.settings") && strcmp(app->id, "com.openwave.shell");
}

void appd_application_action(Manager *m, const char *id, const char *action, GDBusMethodInvocation *call)
{
    App *app = appd_lookup(m, id);
    if (!app || !manageable(app)) {
        g_dbus_method_invocation_return_dbus_error(call, APPD_ERROR,
            app ? "This application cannot be stopped or cleared" : "Application is not installed");
        return;
    }
    if (strcmp(action, "stop") && strcmp(action, "cache") && strcmp(action, "data")) {
        g_dbus_method_invocation_return_dbus_error(call, APPD_ERROR, "Unknown storage scope");
        return;
    }
    Request *request = g_new0(Request, 1);
    request->manager = m;
    request->id = g_strdup(app->id);
    request->action = !strcmp(action, "stop") ? ACTION_STOP : !strcmp(action, "data") ? ACTION_DATA : ACTION_CACHE;
    request->call = G_DBUS_METHOD_INVOCATION(g_object_ref(call));
    if (app->android) { appd_android_force_stop(m, app, android_stopped, request); return; }
    if (appd_instance(m, app)) appd_terminate(m, app);
    if (wait_for_stop(request)) g_timeout_add(STOP_POLL_MS, wait_for_stop, request);
}
