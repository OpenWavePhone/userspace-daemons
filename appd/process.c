#define _GNU_SOURCE
#include "appd.h"
#include "OpenWaveSELinux.h"
#include <glib-unix.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/vfs.h>
#include <sys/signalfd.h>
#include <linux/magic.h>
#include <unistd.h>

Instance *appd_instance(Manager *m, App *app)
{
    for (guint i = m->instances->len; i > 0; --i) {
        Instance *instance = g_ptr_array_index(m->instances, i - 1);
        if (instance->app == app) return instance;
    }
    return NULL;
}

void appd_emit(Manager *m, const char *signal, GVariant *parameters)
{
    if (m->bus) g_dbus_connection_emit_signal(m->bus, NULL, APPD_PATH, APPD_INTERFACE, signal, parameters, NULL);
}

void appd_state(Manager *m, App *app, const char *state, const char *error)
{
    g_free(app->state); app->state = g_strdup(state);
    g_free(app->error); app->error = g_strdup(error ? error : "");
    Instance *instance = appd_instance(m, app);
    appd_emit(m, "ApplicationStateChanged", g_variant_new("(ssus)", app->id, state,
        instance ? instance->pid : 0, app->error));
}

static gboolean uri_allowed(App *app, const char *argument)
{
    char *scheme = g_uri_parse_scheme(argument);
    gboolean allowed = FALSE;
    for (char **declared = app->schemes; scheme && declared && *declared; ++declared)
        allowed |= !g_ascii_strcasecmp(*declared, scheme)
            || (app->android && !strcmp(*declared, "sms") && !g_ascii_strcasecmp(scheme, "smsto"));
    g_free(scheme);
    return allowed;
}

gboolean appd_arguments(App *app, char **arguments, GError **error)
{
    guint count = g_strv_length(arguments);
    if (app->android) {
        if (count > 1 || (count && (strlen(arguments[0]) > 2048 || strchr(arguments[0], '\n') || arguments[0][0] == '/' || !uri_allowed(app, arguments[0])))) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "This Android application accepts one link of a scheme it declares");
            return FALSE;
        }
        return TRUE;
    }
    if ((!app->paths && count) || count > 16) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "This application does not accept these arguments");
        return FALSE;
    }
    for (guint i = 0; i < count; ++i)
        if (strlen(arguments[i]) > 4096 || strchr(arguments[i], '\n') || (arguments[i][0] != '/' && !uri_allowed(app, arguments[i]))) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Application arguments must be absolute file paths or URIs of a declared scheme");
            return FALSE;
        }
    return TRUE;
}

static guint64 start_time(GPid pid)
{
    char *path = g_strdup_printf("/proc/%d/stat", pid), *contents = NULL;
    g_file_get_contents(path, &contents, NULL, NULL); g_free(path);
    if (!contents) return 0;
    char *end = strrchr(contents, ')'); guint64 result = 0;
    if (end && end[1] == ' ') {
        char **fields = g_strsplit(end + 2, " ", -1);
        if (g_strv_length(fields) > 19) result = g_ascii_strtoull(fields[19], NULL, 10);
        g_strfreev(fields);
    }
    g_free(contents); return result;
}

static void journal(Instance *instance, gboolean remove)
{
    char *path = g_strdup_printf("%s/%d.ini", instance->manager->state_dir, instance->pid);
    if (remove) unlink(path);
    else {
        GKeyFile *file = g_key_file_new();
        g_key_file_set_string(file, "Process", "AppId", instance->app->id);
        g_key_file_set_string(file, "Process", "Executable", instance->app->argv[0]);
        g_key_file_set_uint64(file, "Process", "Pid", instance->pid);
        g_key_file_set_uint64(file, "Process", "StartTime", instance->start_time);
        g_key_file_save_to_file(file, path, NULL);
        g_key_file_unref(file);
    }
    g_free(path);
}

static void kill_cgroup(const char *directory)
{
    if (!directory) return;
    char *path = g_build_filename(directory, "cgroup.kill", NULL);
    int fd = open(path, O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd >= 0) { if (write(fd, "1", 1) < 0) g_warning("appd: cgroup cleanup failed: %s", g_strerror(errno)); close(fd); }
    g_free(path); rmdir(directory);
}

static void remove_preview(GPid pid)
{
    const char *directory = "/tmp/openwave/process/preview";
    GDir *dir = g_dir_open(directory, 0, NULL);
    if (!dir) return;
    char *prefix = g_strdup_printf("%d-", pid);
    const char *name;
    while ((name = g_dir_read_name(dir))) {
        if (!g_str_has_prefix(name, prefix) || !g_str_has_suffix(name, ".jpg")) continue;
        char *path = g_build_filename(directory, name, NULL); unlink(path); g_free(path);
    }
    g_free(prefix); g_dir_close(dir);
}

static gboolean prepare_output(Instance *instance, GError **error)
{
    char *cache = g_build_filename(instance->data, "Cache", NULL);
    int directory = open(cache, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    g_free(cache);
    struct stat st;
    if (directory < 0 || fstat(directory, &st) || st.st_uid != instance->uid) {
        if (directory >= 0) close(directory);
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "Application output directory is not protected storage");
        return FALSE;
    }
    gboolean okay = TRUE;
    for (guint i = 0; i < 2 && okay; ++i) {
        char *uuid = g_uuid_string_random();
        char *name = g_strdup_printf(".launch-%s", uuid); g_free(uuid);
        int fd = openat(directory, name, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0) okay = FALSE;
        else {
            instance->output_fds[i] = fd;
            okay = !fchown(fd, instance->uid, instance->uid) && !fchmod(fd, 0600);
            if (unlinkat(directory, name, 0)) okay = FALSE;
        }
        g_free(name);
    }
    int saved = errno;
    close(directory);
    if (!okay) g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved),
        "Cannot prepare private application output: %s", g_strerror(saved));
    return okay;
}

static void collect_output(Instance *instance)
{
    for (guint i = 0; i < 2; ++i) {
        int fd = instance->output_fds[i];
        if (fd < 0) continue;
        struct stat st;
        if (!fstat(fd, &st) && st.st_size > 0) {
            char text[8193];
            off_t offset = st.st_size > 8192 ? st.st_size - 8192 : 0;
            ssize_t count = pread(fd, text, sizeof(text) - 1, offset);
            if (count > 0) {
                text[count] = 0;
                char *escaped = g_strescape(text, NULL);
                g_printerr("appd: child appId=%s pid=%d %s=\"%s\"\n", instance->app->id,
                    instance->pid, i ? "stderr" : "stdout", escaped);
                g_free(escaped);
            }
        }
        close(fd); instance->output_fds[i] = -1;
    }
}

static void exited(GPid pid, gint status, gpointer data)
{
    Instance *instance = data; Manager *m = instance->manager; App *app = instance->app;
    gboolean expected = instance->stopping || (WIFEXITED(status) && WEXITSTATUS(status) == 0);
    g_message("appd: exited appId=%s pid=%d wait-status=%d stopping=%s", app->id,
        pid, status, instance->stopping ? "true" : "false");
    char exit_detail[96];
    if (WIFEXITED(status)) snprintf(exit_detail, sizeof exit_detail, "Exited with status %d", WEXITSTATUS(status));
    else if (WIFSIGNALED(status)) snprintf(exit_detail, sizeof exit_detail, "Killed by signal %d", WTERMSIG(status));
    else snprintf(exit_detail, sizeof exit_detail, "Wait status %d", status);
    appd_trace(expected ? 1 : 4, "app.instance.exit", instance->launch_id, app->id, "exit",
        instance->stopping ? "stopped" : expected ? "exited" : "crashed", instance->launched_at, (guint)pid, exit_detail);
    if (instance->deadline) g_source_remove(instance->deadline);
    appd_forget(instance);
    kill(-pid, SIGKILL);
    kill_cgroup(instance->cgroup);
    journal(instance, TRUE);
    remove_preview(pid);
    char *socket = g_strdup_printf("%s/openwave-app-%d.socket", instance->runtime, pid);
    unlink(socket); g_free(socket);
    g_spawn_close_pid(pid);
    appd_services_event(m, "ApplicationTerminated", app, instance);
    g_ptr_array_remove_fast(m->instances, instance);
    collect_output(instance);
    appd_release_isolation(instance); g_free(instance->cgroup); g_free(instance->launch_id); g_free(instance);
    if (expected) appd_emit(m, "ApplicationStopped", g_variant_new("(si)", app->id, status));
    else appd_emit(m, "ApplicationCrashed", g_variant_new("(si)", app->id, status));
    appd_state(m, app, appd_instance(m, app) ? "Running" : expected ? "Stopped" : "Crashed",
        expected ? "" : "Application exited unexpectedly");
    g_autofree char *id = g_strdup(app->id);
    appd_registry_scan(m);
    appd_application_ended(m, id);
    if (m->quitting && !m->instances->len) g_main_loop_quit(m->loop);
}

static gboolean child_events(gint fd, GIOCondition condition, gpointer data)
{
    (void)condition;
    Manager *m = data;
    struct signalfd_siginfo event;
    while (read(fd, &event, sizeof(event)) == sizeof(event)) {}
    int status;
    GPid pid;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        gboolean matched = FALSE;
        for (guint i = 0; i < m->instances->len; ++i) {
            Instance *instance = g_ptr_array_index(m->instances, i);
            if (instance->pid == pid) { exited(pid, status, instance); matched = TRUE; break; }
        }
        if (!matched && !appd_deploy_child_exited(m, pid, status)) appd_android_child_exited(m, pid, status);
    }
    return G_SOURCE_CONTINUE;
}

gboolean appd_watch_children(Manager *m, GError **error)
{
    sigset_t mask;
    sigemptyset(&mask); sigaddset(&mask, SIGCHLD);
    if (sigprocmask(SIG_BLOCK, &mask, NULL)) {
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno), "Cannot block child signals: %s", g_strerror(errno)); return FALSE;
    }
    int fd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
    if (fd < 0) {
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno), "Cannot monitor child signals: %s", g_strerror(errno)); return FALSE;
    }
    g_unix_fd_add(fd, G_IO_IN, child_events, m);
    return TRUE;
}

static gboolean force_exit(gpointer data)
{
    Instance *instance = data; instance->deadline = 0;
    g_warning("appd: control quit-timeout appId=%s pid=%d", instance->app->id, instance->pid);
    kill(-instance->pid, SIGKILL);
    kill_cgroup(instance->cgroup);
    return G_SOURCE_REMOVE;
}

typedef struct {
    Manager *manager;
    GPid pid;
    char *app_id;
    char **arguments;
    gboolean quit;
    gboolean refresh;
    guint patience;
    guint retries;
    GCancellable *cancel;
    guint timeout;
    GSocketConnection *connection;
    char *message;
    char reply[16385];
    gsize reply_size;
} Command;

static Instance *command_instance(Command *c)
{
    for (guint i = 0; i < c->manager->instances->len; ++i) {
        Instance *instance = g_ptr_array_index(c->manager->instances, i);
        if (instance->pid == c->pid) return instance;
    }
    return NULL;
}

static void send_command(Command *command);
static gboolean retry_command(gpointer data)
{
    send_command(data); return G_SOURCE_REMOVE;
}
static void command_done(Command *c, gboolean success)
{
    if (c->timeout) { g_source_remove(c->timeout); c->timeout = 0; }
    g_clear_object(&c->connection); g_clear_object(&c->cancel);
    Instance *instance = command_instance(c);
    if (!success && instance && !c->quit && !c->refresh && !instance->stopping && c->retries--) {
        g_timeout_add(100, retry_command, c); return;
    }
    if (c->quit) {
        if (success) {
            g_message("appd: control quit-ack appId=%s pid=%d", c->app_id, c->pid);
        } else if (instance) {
            g_warning("appd: control quit-fallback appId=%s pid=%d", c->app_id, c->pid);
            kill(-c->pid, SIGTERM);
        } else {
            g_warning("appd: control quit-noack-exited appId=%s pid=%d", c->app_id, c->pid);
        }
    }
    if (c->refresh) { if (instance) appd_refreshed(instance); }
    else if (instance && !c->quit && !instance->stopping) {
        if (success) appd_emit(c->manager, "ActivationRequested", g_variant_new("(su)", instance->app->id, c->pid));
        else appd_emit(c->manager, "OperationFailed", g_variant_new("(ss)", instance->app->id, "Application activation endpoint is unavailable"));
    }
    g_strfreev(c->arguments); g_free(c->message); g_free(c->app_id); g_free(c);
}
static gboolean command_timeout(gpointer data)
{
    Command *c = data; c->timeout = 0; g_cancellable_cancel(c->cancel); return G_SOURCE_REMOVE;
}
static void read_reply(GObject *source, GAsyncResult *result, gpointer data)
{
    Command *c = data;
    gssize size = g_input_stream_read_finish(G_INPUT_STREAM(source), result, NULL);
    if (size <= 0) { command_done(c, FALSE); return; }
    c->reply_size += size; c->reply[c->reply_size] = 0;
    char *newline = strchr(c->reply, '\n');
    if (newline) {
        *newline = 0;
        command_done(c, !strcmp(c->reply, "{\"error\":\"\"}") || !strcmp(c->reply, "{\"error\": \"\"}"));
    } else if (c->reply_size == sizeof(c->reply) - 1) command_done(c, FALSE);
    else g_input_stream_read_async(G_INPUT_STREAM(source), c->reply + c->reply_size,
        sizeof(c->reply) - c->reply_size - 1, G_PRIORITY_DEFAULT, c->cancel, read_reply, c);
}
static void written(GObject *source, GAsyncResult *result, gpointer data)
{
    Command *c = data;
    if (!g_output_stream_write_all_finish(G_OUTPUT_STREAM(source), result, NULL, NULL)) { command_done(c, FALSE); return; }
    GInputStream *input = g_io_stream_get_input_stream(G_IO_STREAM(c->connection));
    g_input_stream_read_async(input, c->reply, sizeof(c->reply) - 1, G_PRIORITY_DEFAULT, c->cancel, read_reply, c);
}
static void connected(GObject *source, GAsyncResult *result, gpointer data)
{
    Command *c = data;
    c->connection = g_socket_client_connect_finish(G_SOCKET_CLIENT(source), result, NULL);
    if (!c->connection) { command_done(c, FALSE); return; }
    Instance *instance = command_instance(c);
    if (!instance) { command_done(c, FALSE); return; }
    struct ucred peer; socklen_t size = sizeof(peer);
    int fd = g_socket_get_fd(g_socket_connection_get_socket(c->connection));
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) ||
        size != sizeof(peer) || peer.uid != instance->uid || peer.pid != c->pid) {
        command_done(c, FALSE); return;
    }
    g_output_stream_write_all_async(g_io_stream_get_output_stream(G_IO_STREAM(c->connection)),
        c->message, strlen(c->message), G_PRIORITY_DEFAULT, c->cancel, written, c);
}
static void send_command(Command *c)
{
    if (!command_instance(c)) { command_done(c, FALSE); return; }
    c->cancel = g_cancellable_new();
    c->reply_size = 0;
    c->timeout = g_timeout_add(c->patience, command_timeout, c);
    char *path = g_strdup_printf("%s/openwave-app-%d.socket", command_instance(c)->runtime, c->pid);
    GSocketAddress *address = g_unix_socket_address_new(path); g_free(path);
    GSocketClient *client = g_socket_client_new();
    g_socket_client_connect_async(client, G_SOCKET_CONNECTABLE(address), c->cancel, connected, c);
    g_object_unref(address); g_object_unref(client);
}
static void quote(GString *text, const char *value)
{
    g_string_append_c(text, '"');
    for (const unsigned char *p = (const unsigned char *)value; *p; ++p) {
        if (*p == '"' || *p == '\\') g_string_append_c(text, '\\');
        if (*p < 32) g_string_append_printf(text, "\\u%04x", *p);
        else g_string_append_c(text, *p);
    }
    g_string_append_c(text, '"');
}
static Command *command_new(Instance *instance, guint patience)
{
    Command *c = g_new0(Command, 1); c->manager = instance->manager; c->pid = instance->pid;
    c->app_id = g_strdup(instance->app->id); c->patience = patience;
    return c;
}
void appd_ask_to_refresh(Instance *instance, guint milliseconds)
{
    Command *c = command_new(instance, milliseconds);
    c->refresh = TRUE; c->message = g_strdup("{\"command\":\"refresh\"}\n"); send_command(c);
}
static void command(Instance *instance, char **arguments, gboolean quit, guint patience)
{
    Command *c = command_new(instance, patience);
    c->quit = quit; c->retries = quit ? 0 : 8; c->arguments = g_strdupv(arguments);
    GString *json = g_string_new(quit ? "{\"command\":\"quit\"}\n" : "{\"command\":\"activate\",\"arguments\":[");
    if (!quit) {
        for (guint i = 0; arguments && arguments[i]; ++i) {
            if (i) g_string_append_c(json, ',');
            quote(json, arguments[i]);
        }
        g_string_append(json, "]}\n");
    }
    c->message = g_string_free(json, FALSE); send_command(c);
}

void appd_activate(Manager *m, Instance *instance, char **arguments)
{
    appd_wake(instance);
    if (arguments && arguments[0]) command(instance, arguments, FALSE, 1000);
    else appd_emit(m, "ActivationRequested", g_variant_new("(su)", instance->app->id, instance->pid));
}

typedef struct { Manager *manager; Instance *instance; pid_t parent; const char *cgroup_procs; } Setup;
static void child_failure(const char *message)
{
    ssize_t ignored = write(STDERR_FILENO, message, strlen(message)); (void)ignored;
    _exit(126);
}
static void child_setup(gpointer data)
{
    Setup *setup = data; Instance *instance = setup->instance;
    if (setsid() < 0) child_failure("appd: cannot create application process group\n");
    sigset_t mask; sigemptyset(&mask); sigprocmask(SIG_SETMASK, &mask, NULL);
    if (setup->cgroup_procs) {
        int fd = open(setup->cgroup_procs, O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0 || write(fd, "0", 1) != 1) {
            char message[96];
            snprintf(message, sizeof(message), "appd: cannot join application cgroup (%s: errno %d)\n",
                     fd < 0 ? "open" : "write", errno);
            child_failure(message);
        }
        close(fd);
    }
    umask(0077);
    if (!appd_trusted_app(instance->app) && openwave_selinux_app_exec()) child_failure("appd: cannot select application SELinux domain\n");
    if (appd_enter_namespace(instance)) child_failure("appd: cannot enter prepared namespaces\n");
    gid_t groups[2]; size_t group_count = 0;
    if (instance->render_gid) groups[group_count++] = instance->render_gid;
    if (instance->storage_gid) groups[group_count++] = instance->storage_gid;
    if (geteuid() == 0 && (setgroups(group_count, group_count ? groups : NULL) || setgid(instance->uid) || setuid(instance->uid))) child_failure("appd: cannot drop application credentials\n");
    if (geteuid() != instance->uid || getegid() != instance->uid) child_failure("appd: application credential verification failed\n");
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) < 0 || getppid() != setup->parent) child_failure("appd: application supervisor changed during launch\n");
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0 || appd_enforce_isolation(instance)) child_failure("appd: cannot enforce application Landlock policy\n");
    if (!appd_trusted_app(instance->app) && appd_install_seccomp()) child_failure("appd: cannot install application syscall filter\n");
}

static char **environment(Manager *m, App *app, Instance *instance)
{
    char **env = g_new0(char *, 1);
    const char *names[] = {"LANG", "LC_ALL", "LC_MESSAGES", "LC_CTYPE", NULL};
    for (guint i = 0; names[i]; ++i)
        if (g_getenv(names[i])) env = g_environ_setenv(env, names[i], g_getenv(names[i]), TRUE);
    const char *pairs[][2] = {{"PATH", "/usr/bin:/bin"}, {"QT_QPA_PLATFORM", "wayland"},
        {"QT_WAYLAND_DISABLE_WINDOWDECORATION", "1"},
        {"XDG_SESSION_TYPE", "wayland"}, {"GDK_BACKEND", "wayland"}, {"SDL_VIDEODRIVER", "wayland"},
        {"QSG_RHI_BACKEND", "opengl"}, {"DBUS_SYSTEM_BUS_ADDRESS", "unix:path=/run/dbus/system_bus_socket"},
        {"OPENWAVE_APP_ID", app->id}, {"HOME", m->home}, {"USER", m->user}, {"LOGNAME", m->user},
        {"XDG_RUNTIME_DIR", instance->runtime}, {"OPENWAVE_SESSION_USER", m->user}};
    for (guint i = 0; i < G_N_ELEMENTS(pairs); ++i) env = g_environ_setenv(env, pairs[i][0], pairs[i][1], TRUE);
    char *wayland = g_build_filename(m->runtime, appd_wayland_socket(), NULL);
    env = g_environ_setenv(env, "WAYLAND_DISPLAY", wayland, TRUE); g_free(wayland);
    char *session = appd_trusted_app(app) ? g_strdup_printf("unix:path=%s/bus", m->runtime)
        : g_strdup("unix:path=/run/openwave/session-bus");
    env = g_environ_setenv(env, "DBUS_SESSION_BUS_ADDRESS", session, TRUE); g_free(session);
    char *config = m->uid == 0 ? g_strdup("/var/lib/openwave") : g_build_filename(m->home, ".config", NULL);
    char *state = g_build_filename(config, "state", NULL);
    env = g_environ_setenv(env, "XDG_CONFIG_HOME", config, TRUE);
    env = g_environ_setenv(env, "XDG_STATE_HOME", state, TRUE);
    if (!appd_trusted_app(app)) {
        env = g_environ_setenv(env, "WAYLAND_DISPLAY", "/run/openwave/wayland-0", TRUE);
        env = g_environ_setenv(env, "PIPEWIRE_RUNTIME_DIR", "/run/openwave", TRUE);
        char *private_config = g_build_filename(instance->data, "Config", NULL);
        env = g_environ_setenv(env, "XDG_CONFIG_HOME", private_config, TRUE); g_free(private_config);
        char *private_state = g_build_filename(instance->data, "Data", NULL);
        env = g_environ_setenv(env, "XDG_STATE_HOME", private_state, TRUE); g_free(private_state);
        char *private_data = g_build_filename(instance->data, "Data", NULL);
        env = g_environ_setenv(env, "XDG_DATA_HOME", private_data, TRUE); g_free(private_data);
        env = g_environ_setenv(env, "HOME", instance->data, TRUE);
        char *temporary = g_build_filename(instance->runtime, "tmp", NULL);
        env = g_environ_setenv(env, "TMPDIR", temporary, TRUE); g_free(temporary);
    }
    char *cache = g_build_filename(instance->data, "Cache", NULL);
    if (*app->bundle) {
        char *plugins = g_strdup_printf("%s/plugins:/usr/plugins", app->bundle);
        char *qml = g_strdup_printf("%s/qml:/usr/qml:/usr/lib64/qt6/qml", app->bundle);
        env = g_environ_setenv(env, "QT_PLUGIN_PATH", plugins, TRUE);
        env = g_environ_setenv(env, "QML_IMPORT_PATH", qml, TRUE);
        env = g_environ_setenv(env, "OPENWAVE_BUNDLE_ROOT", app->bundle, TRUE);
        g_free(plugins); g_free(qml);
    }
    if (appd_engine_bundle(app)) env = g_environ_setenv(env, "OPENWAVE_WEB_ENGINE_ROOT", appd_engine_bundle(app), TRUE);
    env = g_environ_setenv(env, "XDG_CACHE_HOME", cache, TRUE);
    g_free(cache);
    g_free(config); g_free(state); return env;
}

static gboolean launch_inner(Manager *m, App *app, char **arguments, gboolean file, GError **error)
{
    gint64 began = g_get_monotonic_time();
    g_autofree char *delivered = NULL;
    char *delivered_args[] = {NULL, NULL};
    char *socket = g_build_filename(m->runtime, appd_wayland_socket(), NULL);
    struct stat st;
    gboolean ready = m->ready && !m->quitting && lstat(socket, &st) == 0 && S_ISSOCK(st.st_mode) && st.st_uid == m->uid;
    g_free(socket);
    if (!ready) { g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY, "The Wayland session is not ready"); return FALSE; }
    if (app->removing || appd_webapp_pending(app)) { g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY, "Application is being uninstalled"); return FALSE; }
    Instance *existing = appd_instance(m, app);
    if (existing && existing->stopping) { g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY, "Application is stopping"); return FALSE; }
    if (existing && app->single) {
        if (file && !appd_trusted_app(app)) {
            delivered = appd_deliver_file(existing, arguments[0], error);
            if (!delivered) return FALSE;
            delivered_args[0] = delivered; arguments = delivered_args;
        }
        appd_activate(m, existing, arguments);
        appd_trace(1, "app.launch.activate", m->launch_id, app->id, "activate", "existing", m->launch_requested,
            (guint)existing->pid, "Activated the running instance");
        return TRUE;
    }
    if (!appd_validate_bundle(app, error)) return FALSE;
    Instance *instance = g_new0(Instance, 1); instance->manager = m; instance->app = app;
    instance->output_fds[0] = instance->output_fds[1] = -1;
    if (!appd_prepare_isolation(m, instance, error)) {
        appd_release_isolation(instance); g_free(instance); return FALSE;
    }
    if (file && !appd_trusted_app(app)) {
        delivered = appd_deliver_file(instance, arguments[0], error);
        if (!delivered) { appd_release_isolation(instance); g_free(instance); return FALSE; }
        delivered_args[0] = delivered; arguments = delivered_args;
    }
    appd_publish_preferences(m);
    if (!appd_prepare_namespace(instance, error)) {
        appd_release_isolation(instance); g_free(instance);
        appd_state(m, app, "Stopped", error && *error ? (*error)->message : "Namespace setup failed");
        return FALSE;
    }
    appd_trace(1, "app.launch.sandbox", m->launch_id, app->id, "sandbox", "ready", began, 0,
        instance->namespace_sandboxed ? "Isolation and namespace prepared" : "Isolation prepared without a namespace sandbox");
    GPtrArray *argv = g_ptr_array_new();
    for (char **p = app->argv; *p; ++p) g_ptr_array_add(argv, *p);
    for (char **p = arguments; *p; ++p) g_ptr_array_add(argv, *p);
    g_ptr_array_add(argv, NULL);
    appd_publish_preferences(m);
    char **env = environment(m, app, instance);
    char *procs = NULL;
    if (m->cgroup_root) {
        char *uuid = g_uuid_string_random();
        char *name = g_strconcat("app-", uuid, NULL); g_free(uuid);
        instance->cgroup = g_build_filename(m->cgroup_root, name, NULL); g_free(name);
        if (mkdir(instance->cgroup, 0755)) {
            g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno), "Cannot create application cgroup: %s", g_strerror(errno));
            appd_release_isolation(instance); g_free(instance->cgroup); g_free(instance); g_strfreev(env); g_ptr_array_unref(argv); return FALSE;
        }
        procs = g_build_filename(instance->cgroup, "cgroup.procs", NULL);
        if (!appd_trusted_app(app)) {
            char *limit_path = g_build_filename(instance->cgroup, "pids.max", NULL);
            char *limit = g_strdup_printf("%u", m->pids_max);
            int fd = open(limit_path, O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
            gboolean configured = fd >= 0 && write(fd, limit, strlen(limit)) == (ssize_t)strlen(limit);
            if (fd >= 0) close(fd);
            g_free(limit); g_free(limit_path);
            if (!configured) {
                g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Cannot limit application processes");
                kill_cgroup(instance->cgroup); appd_release_isolation(instance);
                g_free(instance->cgroup); g_free(instance); g_free(procs); g_strfreev(env); g_ptr_array_unref(argv); return FALSE;
            }
        }
    }
    Setup setup = {m, instance, getpid(), procs};
    appd_state(m, app, "Starting", "");
    const int targets[] = {3, 4, 5, 6};
    gboolean okay = prepare_output(instance, error) && g_spawn_async_with_pipes_and_fds("/", (const char *const *)argv->pdata,
        (const char *const *)env, G_SPAWN_DO_NOT_REAP_CHILD, child_setup, &setup, -1, instance->output_fds[0], instance->output_fds[1],
        instance->namespace_fds, targets, instance->namespace_sandboxed ? 4 : 0,
        &instance->pid, NULL, NULL, NULL, error);
    appd_close_namespace(instance);
    g_free(procs); g_strfreev(env); g_ptr_array_unref(argv);
    if (!okay) {
        collect_output(instance);
        kill_cgroup(instance->cgroup); appd_release_isolation(instance); g_free(instance->cgroup); g_free(instance);
        appd_state(m, app, "Stopped", error && *error ? (*error)->message : "Launch failed"); return FALSE;
    }
    instance->start_time = start_time(instance->pid);
    instance->launch_id = g_strdup(m->launch_id);
    instance->launch_requested = m->launch_requested;
    instance->launched_at = g_get_monotonic_time();
    appd_trace(1, "app.launch.exec", m->launch_id, app->id, "exec", "started", m->launch_requested,
        (guint)instance->pid, "Application process started");
    g_ptr_array_add(m->instances, instance); journal(instance, FALSE); appd_started(instance);
    appd_state(m, app, "Running", "");
    appd_services_event(m, "ApplicationLaunched", app, instance);
    appd_emit(m, "ApplicationStarted", g_variant_new("(su)", app->id, instance->pid));
    return TRUE;
}

static gboolean launch(Manager *m, App *app, char **arguments, gboolean file, GError **error)
{
    gboolean owned = !m->launch_id;
    if (owned) {
        char *id = g_uuid_string_random();
        appd_trace_context(m, id, g_get_monotonic_time());
        g_free(id);
        appd_trace(1, "app.launch.request", m->launch_id, app->id, "request", "internal", 0, 0, "Launch requested inside appd");
    }
    gboolean launched = launch_inner(m, app, arguments, file, error);
    if (!launched && owned)
        appd_trace(4, "app.launch.failed", m->launch_id, app->id, "launch", "failed", m->launch_requested, 0,
            error && *error ? (*error)->message : "Launch failed");
    if (owned) appd_trace_context(m, NULL, 0);
    return launched;
}

void appd_terminate(Manager *m, App *app)
{
    for (guint i = 0; i < m->instances->len; ++i) {
        Instance *instance = g_ptr_array_index(m->instances, i);
        if (instance->app != app || instance->stopping) continue;
        instance->stopping = TRUE;
        /* Whoever slept has to get its memory back first. */
        guint times = instance->activity == APPD_ASLEEP ? 2 : 1;
        appd_wake(instance);
        instance->deadline = g_timeout_add(times * m->shutdown_ms, force_exit, instance);
        command(instance, NULL, TRUE, times * 1000);
    }
    appd_state(m, app, appd_instance(m, app) ? "Stopping" : "Stopped", "");
}
void appd_stop_all(Manager *m)
{
    GHashTableIter iter; gpointer value;
    g_hash_table_iter_init(&iter, m->apps);
    while (g_hash_table_iter_next(&iter, NULL, &value)) appd_terminate(m, value);
}
void appd_renderer_lost(Manager *m)
{
    m->ready = FALSE; m->renderer_pid = 0; m->shell_pid = 0; g_clear_pointer(&m->renderer, g_free);
    g_hash_table_remove_all(m->pending);
    appd_set_on_screen(m, NULL);
    appd_stop_all(m);
}
void appd_recover(Manager *m)
{
    struct statfs fs;
    if (!statfs("/sys/fs/cgroup", &fs) && (unsigned long)fs.f_type == CGROUP2_SUPER_MAGIC) {
        m->cgroup_root = g_strdup("/sys/fs/cgroup/openwave-apps");
        if (g_mkdir_with_parents(m->cgroup_root, 0755)) g_clear_pointer(&m->cgroup_root, g_free);
        static int root_procs = -1;
        if (root_procs < 0) {
            root_procs = open("/sys/fs/cgroup/cgroup.procs", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
            if (root_procs < 0) g_warning("appd: cannot pin the root cgroup control file: %s", g_strerror(errno));
        }
        const char *controls[] = {"/sys/fs/cgroup/cgroup.subtree_control", "/sys/fs/cgroup/openwave-apps/cgroup.subtree_control"};
        for (guint i = 0; m->cgroup_root && i < G_N_ELEMENTS(controls); ++i) {
            int fd = open(controls[i], O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
            gboolean okay = fd >= 0 && write(fd, "+pids", 5) == 5;
            if (fd >= 0) close(fd);
            if (!okay) {
                g_warning("appd: cannot enable cgroup task limits");
                g_clear_pointer(&m->cgroup_root, g_free);
            }
        }
        if (m->cgroup_root) {
            GDir *groups = g_dir_open(m->cgroup_root, 0, NULL);
            const char *name;
            while (groups && (name = g_dir_read_name(groups))) {
                if (!g_str_has_prefix(name, "app-")) continue;
                char *path = g_build_filename(m->cgroup_root, name, NULL);
                kill_cgroup(path); g_free(path);
            }
            if (groups) g_dir_close(groups);
        }
    }
    if (!m->cgroup_root) g_warning("appd: cgroup v2 unavailable; process-group cleanup cannot contain helpers that escape their group");
    g_mkdir_with_parents(m->state_dir, 0700);
    GDir *dir = g_dir_open(m->state_dir, 0, NULL);
    if (!dir) return;
    const char *name;
    while ((name = g_dir_read_name(dir))) {
        if (!g_str_has_suffix(name, ".ini")) continue;
        char *path = g_build_filename(m->state_dir, name, NULL);
        GKeyFile *file = g_key_file_new();
        if (g_key_file_load_from_file(file, path, 0, NULL)) {
            GPid pid = g_key_file_get_uint64(file, "Process", "Pid", NULL);
            guint64 time = g_key_file_get_uint64(file, "Process", "StartTime", NULL);
            char *exe = g_key_file_get_string(file, "Process", "Executable", NULL);
            char *proc = g_strdup_printf("/proc/%d/exe", pid);
            char *actual = g_file_read_link(proc, NULL); g_free(proc);
            if (pid > 1 && time && time == start_time(pid) && !g_strcmp0(exe, actual)
                && getpgid(pid) == pid) kill(-pid, SIGKILL);
            g_free(exe); g_free(actual);
        }
        unlink(path); g_free(path); g_key_file_unref(file);
    }
    g_dir_close(dir);
}

void appd_revoke(Manager *m, App *app)
{
    for (guint i = 0; i < m->instances->len; ++i) {
        Instance *instance = g_ptr_array_index(m->instances, i);
        if (instance->app != app) continue;
        instance->stopping = TRUE;
        kill_cgroup(instance->cgroup); kill(-instance->pid, SIGKILL);
    }
}

static gboolean launch_refused(App *app, GError **error)
{
    if (!app->linux_app || *app->argv[0]) return FALSE;
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "This application's program cannot be started");
    return TRUE;
}

gboolean appd_launch(Manager *m, App *app, char **arguments, GError **error)
{
    if (app->settings_link) {
        App *target = appd_launch_target(m, app);
        char *link[] = {(char *)appd_settings_link(app), NULL};
        if (!target) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "Settings is not installed");
            return FALSE;
        }
        return launch(m, target, link, FALSE, error);
    }
    return !launch_refused(app, error) && launch(m, app, arguments, FALSE, error);
}
gboolean appd_launch_file(Manager *m, App *app, const char *path, GError **error)
{
    if (app->settings_link) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Android Support does not open files");
        return FALSE;
    }
    char *arguments[] = {(char *)path, NULL};
    return !launch_refused(app, error) && appd_arguments(app, arguments, error) && launch(m, app, arguments, TRUE, error);
}
