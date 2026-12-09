#define _GNU_SOURCE
#include "appd.h"
#include "../../sdk/libopenwave-identity/OpenWaveIdentity.h"
#include <errno.h>
#include <grp.h>
#include <string.h>
#include <unistd.h>

#define TRASH_HELPER "/System/Services/openwave-trash"
#define TRASH_PATHS 200
#define TRASH_TOKENS 16
#define TRASH_GID 1023

typedef struct {
    char *app;
    char *sender;
    GPtrArray *records;
} Undo;

typedef struct {
    Manager *manager;
    GDBusMethodInvocation *call;
    char *app;
    char *app_name;
    char *sender;
    GPtrArray *paths;
    GString *input;
    GString *output;
    char *owner;
    char *prompt;
    guint poll;
    gboolean restore;
    char *token;
} Job;

static Job *pending;
static GQueue *undo_order;
static GHashTable *undo_entries;

static void undo_free(gpointer data)
{
    Undo *undo = data;
    g_free(undo->app);
    g_free(undo->sender);
    g_ptr_array_free(undo->records, TRUE);
    g_free(undo);
}

static void job_free(Job *job)
{
    if (pending == job) pending = NULL;
    if (job->poll) g_source_remove(job->poll);
    if (job->paths) g_ptr_array_free(job->paths, TRUE);
    if (job->input) g_string_free(job->input, TRUE);
    if (job->output) g_string_free(job->output, TRUE);
    g_free(job->app);
    g_free(job->app_name);
    g_free(job->sender);
    g_free(job->owner);
    g_free(job->prompt);
    g_free(job->token);
    g_free(job);
}

static void job_fail(Job *job, const char *message)
{
    g_warning("appd: trash request of %s failed: %s", job->app, message);
    g_dbus_method_invocation_return_dbus_error(job->call, APPD_NAME ".Error", message);
    job_free(job);
}

static GDBusConnection *session_bus(Manager *m)
{
    static GDBusConnection *connection;
    if (connection && !g_dbus_connection_is_closed(connection)) return connection;
    g_clear_object(&connection);
    g_autofree char *address = g_strdup_printf("unix:path=%s/bus", m->runtime);
    GError *error = NULL;
    connection = g_dbus_connection_new_for_address_sync(address,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, &error);
    if (!connection) g_warning("appd: no session bus for the Trash confirmation: %s", error ? error->message : "unknown");
    g_clear_error(&error);
    return connection;
}

static void prompt_call(Job *job, const char *method, GVariant *parameters)
{
    GDBusConnection *bus = session_bus(job->manager);
    if (bus && job->owner)
        g_dbus_connection_call(bus, job->owner, "/org/openwave/Prompt", "org.openwave.Prompt1", method, parameters, NULL,
                               G_DBUS_CALL_FLAGS_NONE, 1000, NULL, NULL, NULL);
    else g_variant_unref(g_variant_ref_sink(parameters));
}

static void finish_output(Job *job)
{
    GVariantBuilder done;
    g_variant_builder_init(&done, G_VARIANT_TYPE("as"));
    GPtrArray *records = g_ptr_array_new_with_free_func(g_free);
    guint moved = 0;
    g_auto(GStrv) lines = g_strsplit(job->output->str, "\n", -1);
    for (char **line = lines; *line; ++line) {
        g_auto(GStrv) fields = g_strsplit(*line, "\t", 3);
        if (g_strv_length(fields) != 3) continue;
        g_autofree char *name = g_uri_unescape_string(fields[1], NULL);
        g_autofree char *original = g_uri_unescape_string(fields[2], NULL);
        if (!name || !original) continue;
        if (strcmp(fields[0], "OK")) {
            g_warning("appd: could not %s a file for %s: %s", job->restore ? "restore" : "trash", job->app, original);
            continue;
        }
        ++moved;
        g_variant_builder_add(&done, "s", job->restore ? original : name);
        g_ptr_array_add(records, g_strdup(name));
        g_ptr_array_add(records, g_strdup(original));
    }
    appd_trace(1, job->restore ? "app.trash.restore" : "app.trash.move", NULL, job->app, "trash", "done", 0, 0,
        job->restore ? "Files restored from the Trash" : "Files moved to the Trash");
    if (job->restore) {
        g_ptr_array_free(records, TRUE);
        g_variant_builder_clear(&done);
        g_dbus_method_invocation_return_value(job->call, g_variant_new("(u)", moved));
        job_free(job);
        return;
    }
    GVariantBuilder originals;
    g_variant_builder_init(&originals, G_VARIANT_TYPE("as"));
    for (guint i = 1; i < records->len; i += 2) g_variant_builder_add(&originals, "s", (const char *)records->pdata[i]);
    g_variant_builder_clear(&done);
    char *token = g_uuid_string_random();
    Undo *undo = g_new0(Undo, 1);
    undo->app = g_strdup(job->app);
    undo->sender = g_strdup(job->sender);
    undo->records = records;
    if (!undo_entries) {
        undo_entries = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, undo_free);
        undo_order = g_queue_new();
    }
    g_hash_table_insert(undo_entries, g_strdup(token), undo);
    g_queue_push_tail(undo_order, g_strdup(token));
    while (g_queue_get_length(undo_order) > TRASH_TOKENS) {
        char *old = g_queue_pop_head(undo_order);
        g_hash_table_remove(undo_entries, old);
        g_free(old);
    }
    g_dbus_method_invocation_return_value(job->call, g_variant_new("(s@as)", token, g_variant_builder_end(&originals)));
    g_free(token);
    job_free(job);
}

static gboolean read_output(GIOChannel *channel, GIOCondition condition, gpointer data)
{
    (void)condition;
    Job *job = data;
    char buffer[4096];
    gsize count = 0;
    GIOStatus status = g_io_channel_read_chars(channel, buffer, sizeof(buffer), &count, NULL);
    if (count) g_string_append_len(job->output, buffer, (gssize)count);
    if (status == G_IO_STATUS_NORMAL && job->output->len < 1024 * 1024) return G_SOURCE_CONTINUE;
    if (status == G_IO_STATUS_AGAIN) return G_SOURCE_CONTINUE;
    finish_output(job);
    return G_SOURCE_REMOVE;
}

typedef struct { uid_t uid; gid_t gid; } Account;

static void drop_credentials(gpointer data)
{
    const Account *account = data;
    const gid_t groups[] = {TRASH_GID};
    if (setgroups(1, groups) || setgid(account->gid) || setuid(account->uid)) _exit(126);
}

static void run_helper(Job *job)
{
    char *argv[] = {TRASH_HELPER, job->manager->home, job->restore ? "restore" : "trash", NULL};
    char *envp[] = {"PATH=/usr/bin:/bin", "LANG=C.UTF-8", NULL};
    static Account account;
    account.uid = job->manager->uid;
    account.gid = job->manager->gid;
    gint input = -1, output = -1;
    GPid pid = 0;
    GError *error = NULL;
    if (!g_spawn_async_with_pipes("/", argv, envp, G_SPAWN_DO_NOT_REAP_CHILD | G_SPAWN_STDERR_TO_DEV_NULL,
                                  drop_credentials, &account, &pid, &input, &output, NULL, &error)) {
        g_autofree char *message = g_strdup(error ? error->message : "The Trash helper did not start");
        g_clear_error(&error);
        job_fail(job, message);
        return;
    }
    for (gsize offset = 0; offset < job->input->len;) {
        ssize_t written = write(input, job->input->str + offset, job->input->len - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) break;
        offset += (gsize)written;
    }
    close(input);
    job->output = g_string_new(NULL);
    GIOChannel *channel = g_io_channel_unix_new(output);
    g_io_channel_set_close_on_unref(channel, TRUE);
    g_io_channel_set_encoding(channel, NULL, NULL);
    g_io_channel_set_buffered(channel, FALSE);
    g_io_channel_set_flags(channel, G_IO_FLAG_NONBLOCK, NULL);
    g_io_add_watch(channel, G_IO_IN | G_IO_HUP | G_IO_ERR, read_output, job);
    g_io_channel_unref(channel);
}

static void prompt_answered(GObject *source, GAsyncResult *result, gpointer data);

static gboolean poll_prompt(gpointer data)
{
    Job *job = data;
    GDBusConnection *bus = session_bus(job->manager);
    job->poll = 0;
    if (!bus) {
        job_fail(job, "The confirmation was lost");
        return G_SOURCE_REMOVE;
    }
    g_dbus_connection_call(bus, job->owner, "/org/openwave/Prompt", "org.openwave.Prompt1", "GetResult",
        g_variant_new("(s)", job->prompt), G_VARIANT_TYPE("(bss)"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL, prompt_answered, job);
    return G_SOURCE_REMOVE;
}

static void prompt_answered(GObject *source, GAsyncResult *result, gpointer data)
{
    Job *job = data;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (!reply) {
        g_clear_error(&error);
        job_fail(job, "The confirmation was lost");
        return;
    }
    gboolean finished = FALSE;
    const char *answer = "", *text = "";
    g_variant_get(reply, "(b&s&s)", &finished, &answer, &text);
    if (!finished) {
        job->poll = g_timeout_add(300, poll_prompt, job);
        g_variant_unref(reply);
        return;
    }
    gboolean accepted = !strcmp(answer, "accepted");
    g_variant_unref(reply);
    prompt_call(job, "Acknowledge", g_variant_new("(s)", job->prompt));
    if (!accepted) {
        job_fail(job, "Cancelled");
        return;
    }
    job->input = g_string_new(NULL);
    for (guint i = 0; i < job->paths->len; ++i) {
        const char *path = job->paths->pdata[i];
        g_string_append_len(job->input, path, (gssize)strlen(path) + 1);
    }
    run_helper(job);
}

static void prompt_started(GObject *source, GAsyncResult *result, gpointer data)
{
    Job *job = data;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (!reply) {
        g_autofree char *message = g_strdup_printf("No confirmation could be shown: %s", error ? error->message : "unknown");
        g_clear_error(&error);
        job_fail(job, message);
        return;
    }
    g_variant_get(reply, "(s)", &job->prompt);
    g_variant_unref(reply);
    job->poll = g_timeout_add(300, poll_prompt, job);
}

static char *shown(const char *text)
{
    g_autofree char *valid = g_utf8_make_valid(text, -1);
    GString *out = g_string_new(NULL);
    glong count = 0;
    for (const char *c = valid; *c && count < 60; c = g_utf8_next_char(c), ++count)
        g_string_append_unichar(out, g_unichar_iscntrl(g_utf8_get_char(c)) ? ' ' : g_utf8_get_char(c));
    return g_string_free(out, FALSE);
}

static void ask(Job *job)
{
    GDBusConnection *bus = session_bus(job->manager);
    job->owner = bus ? openwave_session_service_owner(bus, "org.openwave.Prompt", "/run/openwave/promptd.pid", NULL) : NULL;
    if (!job->owner) {
        job_fail(job, "No OpenWave session could be asked to confirm");
        return;
    }
    g_autofree char *name = g_path_get_basename(job->paths->pdata[0]);
    g_autofree char *first = shown(name);
    g_autofree char *app = shown(job->app_name);
    guint count = job->paths->len;
    g_autofree char *title = count == 1 ? g_strdup("Move to Trash?") : g_strdup_printf("Move %u items to Trash?", count);
    g_autofree char *message = count == 1
        ? g_strdup_printf("%s wants to move “%s” to the Trash.", app, first)
        : g_strdup_printf("%s wants to move “%s” and %u more to the Trash.", app, first, count - 1);
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&options, "{sv}", "title", g_variant_new_string(title));
    g_variant_builder_add(&options, "{sv}", "message", g_variant_new_string(message));
    g_variant_builder_add(&options, "{sv}", "acceptLabel", g_variant_new_string("Move"));
    g_variant_builder_add(&options, "{sv}", "cancelLabel", g_variant_new_string("Cancel"));
    g_dbus_connection_call(bus, job->owner, "/org/openwave/Prompt", "org.openwave.Prompt1", "Request",
        g_variant_new("(sa{sv})", "confirmation", &options), G_VARIANT_TYPE("(s)"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL,
        prompt_started, job);
}

static gboolean valid_path(Manager *m, const char *path)
{
    size_t length = strlen(m->home);
    if (strlen(path) > 4096 || strncmp(path, m->home, length) || path[length] != '/' || !g_utf8_validate(path, -1, NULL)) return FALSE;
    g_auto(GStrv) parts = g_strsplit(path + length + 1, "/", -1);
    for (char **part = parts; *part; ++part)
        if (!**part || (*part)[0] == '.') return FALSE;
    return TRUE;
}

void appd_trash_dispatch(Manager *m, Instance *caller, const char *sender, const char *member, GVariant *parameters,
                         GDBusMethodInvocation *call)
{
    if (!caller || !caller->library) {
        g_dbus_method_invocation_return_dbus_error(call, APPD_NAME ".Error",
            "Only an application allowed to read your library may use the Trash");
        return;
    }
    if (pending) {
        g_dbus_method_invocation_return_dbus_error(call, APPD_NAME ".Error", "Another Trash request is waiting");
        return;
    }
    Job *job = g_new0(Job, 1);
    job->manager = m;
    job->call = call;
    job->app = g_strdup(caller->app->id);
    job->app_name = g_strdup(caller->app->name);
    job->sender = g_strdup(sender);
    if (!strcmp(member, "RestoreTrashed")) {
        const char *token = "";
        g_variant_get(parameters, "(&s)", &token);
        Undo *undo = undo_entries ? g_hash_table_lookup(undo_entries, token) : NULL;
        if (!undo || strcmp(undo->app, job->app) || strcmp(undo->sender, sender)) {
            job_fail(job, "There is nothing to restore");
            return;
        }
        job->restore = TRUE;
        job->input = g_string_new(NULL);
        for (guint i = 0; i < undo->records->len; ++i) {
            const char *record = undo->records->pdata[i];
            g_string_append_len(job->input, record, (gssize)strlen(record) + 1);
        }
        g_hash_table_remove(undo_entries, token);
        run_helper(job);
        return;
    }
    g_auto(GStrv) paths = NULL;
    g_variant_get(parameters, "(^as)", &paths);
    guint count = g_strv_length(paths);
    gboolean valid = count >= 1 && count <= TRASH_PATHS;
    for (guint i = 0; valid && i < count; ++i) valid = valid_path(m, paths[i]);
    if (!valid) {
        job_fail(job, "Only your own photos and videos can be moved to the Trash");
        return;
    }
    job->paths = g_ptr_array_new_with_free_func(g_free);
    for (guint i = 0; i < count; ++i) g_ptr_array_add(job->paths, g_strdup(paths[i]));
    pending = job;
    ask(job);
}

void appd_trash_peer_gone(const char *sender)
{
    if (!pending || strcmp(pending->sender, sender) || !pending->prompt || pending->input) return;
    prompt_call(pending, "Cancel", g_variant_new("(s)", pending->prompt));
}
