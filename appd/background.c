/* Applications that aren't on the screen. They may finish what they do for a moment, and then they sleep: their control group
 * is frozen and their own data is pushed out. An application that asks for it in its manifest is woken from time to time to look
 * for news, unless the user has turned that off. Nothing of this happens under a shell that doesn't say what is on the
 * screen. */
#define _GNU_SOURCE
#include "appd.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

enum { START_SECONDS = 30, REFRESH_SECONDS = 20 };
#define PIECE ((guintptr)8 << 20)

static void plan_refresh(Manager *m);

static void report(Instance *instance, const char *code, const char *message)
{
    appd_trace(1, code, NULL, instance->app->id, "background", appd_activity(instance), 0, (guint)instance->pid, message);
}

static int control(const char *cgroup, const char *name, int flags)
{
    g_autofree char *path = g_build_filename(cgroup, name, NULL);
    return open(path, flags | O_CLOEXEC | O_NOFOLLOW);
}

static gboolean freeze(Instance *instance, gboolean frozen)
{
    int fd = control(instance->cgroup, "cgroup.freeze", O_WRONLY);
    gboolean okay = fd >= 0 && write(fd, frozen ? "1" : "0", 1) == 1;
    if (!okay) g_warning("appd: cannot %s appId=%s: %s", frozen ? "freeze" : "wake", instance->app->id, g_strerror(errno));
    if (fd >= 0) close(fd);
    return okay;
}

static gboolean holds(const char *cgroup, const char *name, char *text, gsize size)
{
    int fd = control(cgroup, name, O_RDONLY);
    ssize_t count = fd >= 0 ? read(fd, text, size - 1) : -1;
    if (fd >= 0) close(fd);
    text[count > 0 ? count : 0] = 0;
    return count > 0;
}

/* What a process keeps for itself: its data, without libraries, files and pictures that others may use as well. */
static gboolean own_data(const char *line, guintptr *start, guintptr *end)
{
    unsigned long from, to, inode;
    char rights[5];
    if (sscanf(line, "%lx-%lx %4s %*s %*s %lu", &from, &to, rights, &inode) != 4) return FALSE;
    *start = from; *end = to;
    return !strncmp(rights, "rw", 2) && rights[3] == 'p' && !inode;
}

static void push_out(const char *pid, GCancellable *cancelled)
{
    g_autofree char *path = g_strdup_printf("/proc/%s/maps", pid);
    FILE *maps = fopen(path, "re");
    int process = maps ? (int)syscall(SYS_pidfd_open, atoi(pid), 0) : -1;
    char line[512];
    guintptr start, end;
    while (process >= 0 && fgets(line, sizeof line, maps)) {
        if (!own_data(line, &start, &end)) continue;
        /* In pieces, so that it ends soon when the application is wanted again */
        for (; start < end && !g_cancellable_is_cancelled(cancelled); start += PIECE) {
            struct iovec piece = {(void *)start, MIN(end - start, PIECE)};
            if (syscall(SYS_process_madvise, process, &piece, 1, MADV_PAGEOUT, 0) >= 0) continue;
            if (errno != EPERM && errno != ENOSYS) break; /* locked memory, for example */
            g_warning("appd: cannot push out the memory of pid=%s: %s", pid, g_strerror(errno));
            close(process); process = -1;
            break;
        }
    }
    if (process >= 0) close(process);
    if (maps) fclose(maps);
}

static guint64 own_memory(const char *pid)
{
    g_autofree char *path = g_strdup_printf("/proc/%s/status", pid), *text = NULL;
    const char *size = g_file_get_contents(path, &text, NULL, NULL) ? strstr(text, "\nRssAnon:") : NULL;
    return size ? g_ascii_strtoull(size + strlen("\nRssAnon:"), NULL, 10) : 0;
}

/* Runs in a thread of its own, because a large application takes a while. */
static void squeeze(GTask *task, gpointer source, gpointer data, GCancellable *cancelled)
{
    (void)source;
    const char *cgroup = data;
    char text[256];
    for (int i = 0; i < 40 && holds(cgroup, "cgroup.events", text, sizeof text) && !strstr(text, "frozen 1"); ++i) g_usleep(50000);
    g_autofree char *path = g_build_filename(cgroup, "cgroup.procs", NULL), *list = NULL;
    g_file_get_contents(path, &list, NULL, NULL);
    g_auto(GStrv) processes = g_strsplit(list ? g_strstrip(list) : "", "\n", -1);
    guint64 before = 0, after = 0;
    gint64 began = g_get_monotonic_time();
    for (char **pid = processes; *pid; ++pid) {
        before += own_memory(*pid);
        push_out(*pid, cancelled);
        after += own_memory(*pid);
    }
    g_task_return_pointer(task, g_strdup_printf("Memory of %u processes from %" G_GUINT64_FORMAT " to %" G_GUINT64_FORMAT " MB in %" G_GINT64_FORMAT " ms",
        g_strv_length(processes), before >> 10, after >> 10, (g_get_monotonic_time() - began) / 1000), g_free);
}

static void squeezed(GObject *source, GAsyncResult *result, gpointer application)
{
    (void)source;
    g_autofree char *id = application, *message = g_task_propagate_pointer(G_TASK(result), NULL);
    appd_trace(1, "app.background.memory", NULL, id, "background", "reclaimed", 0, 0, message);
}

static gboolean on_screen(Instance *instance)
{
    return instance->manager->on_screen && g_strv_contains((const char *const *)instance->manager->on_screen, instance->app->id);
}

static void stay_awake(Instance *instance)
{
    if (instance->rest_timer) { g_source_remove(instance->rest_timer); instance->rest_timer = 0; }
    if (instance->squeeze) { g_cancellable_cancel(instance->squeeze); g_clear_object(&instance->squeeze); }
}

static gboolean rest(gpointer data)
{
    Instance *instance = data;
    instance->rest_timer = 0;
    if (!freeze(instance, TRUE)) { instance->activity = APPD_FINISHING; return G_SOURCE_REMOVE; }
    instance->activity = APPD_ASLEEP;
    instance->asleep_since = g_get_monotonic_time();
    report(instance, "app.background.sleep", "Application sleeps");
    instance->squeeze = g_cancellable_new();
    g_autoptr(GTask) task = g_task_new(NULL, instance->squeeze, squeezed, g_strdup(instance->app->id));
    g_task_set_check_cancellable(task, FALSE);
    g_task_set_task_data(task, g_strdup(instance->cgroup), g_free);
    g_task_run_in_thread(task, squeeze);
    plan_refresh(instance->manager);
    return G_SOURCE_REMOVE;
}

/* Whoever isn't on the screen sleeps after this time. */
static void wake(Instance *instance, AppdActivity activity, guint seconds)
{
    stay_awake(instance);
    gboolean slept = instance->activity == APPD_ASLEEP;
    instance->activity = activity;
    if (slept) {
        freeze(instance, FALSE);
        report(instance, "app.background.wake", "Application is awake");
    }
    /* The ones without a window do their work unseen. */
    if (seconds && instance->cgroup && !instance->stopping && !instance->app->windowless)
        instance->rest_timer = g_timeout_add_seconds(seconds, rest, instance);
}

void appd_wake(Instance *instance)
{
    Manager *m = instance->manager;
    if (!m->on_screen || on_screen(instance)) wake(instance, APPD_ON_SCREEN, 0);
    else wake(instance, APPD_FINISHING, m->finish_seconds);
}

/* A new application has more time, because its window isn't there yet. */
void appd_started(Instance *instance)
{
    if (instance->manager->on_screen && !on_screen(instance)) wake(instance, APPD_FINISHING, START_SECONDS);
}

void appd_forget(Instance *instance)
{
    stay_awake(instance);
    instance->activity = APPD_ON_SCREEN;
}

/* ids is NULL when no shell tells. */
void appd_set_on_screen(Manager *m, char **ids)
{
    g_strfreev(m->on_screen);
    m->on_screen = g_strdupv(ids);
    for (guint i = 0; i < m->instances->len; ++i) {
        Instance *instance = g_ptr_array_index(m->instances, i);
        if (!ids || on_screen(instance)) wake(instance, APPD_ON_SCREEN, 0);
        else if (instance->activity == APPD_ON_SCREEN) wake(instance, APPD_FINISHING, m->finish_seconds);
    }
}

const char *appd_activity(Instance *instance)
{
    static const char *const names[] = {"on-screen", "finishing", "asleep", "refreshing"};
    return instance ? names[instance->activity] : "";
}

/* One application refreshes at a time, the one that has slept longest first. */
static Instance *next_to_refresh(Manager *m)
{
    Instance *next = NULL;
    if (m->no_refresh) return NULL;
    for (guint i = 0; i < m->instances->len; ++i) {
        Instance *instance = g_ptr_array_index(m->instances, i);
        if (instance->activity == APPD_REFRESHING) return NULL;
        if (instance->activity == APPD_ASLEEP && instance->app->background_refresh
            && (!next || instance->asleep_since < next->asleep_since)) next = instance;
    }
    return next;
}

static gboolean refresh(gpointer data)
{
    Manager *m = data;
    m->refresh_timer = 0;
    Instance *instance = next_to_refresh(m);
    if (!instance) return G_SOURCE_REMOVE;
    wake(instance, APPD_REFRESHING, REFRESH_SECONDS);
    appd_ask_to_refresh(instance, REFRESH_SECONDS * 1000);
    return G_SOURCE_REMOVE;
}

static void plan_refresh(Manager *m)
{
    if (m->refresh_timer) { g_source_remove(m->refresh_timer); m->refresh_timer = 0; }
    Instance *instance = next_to_refresh(m);
    if (!instance) return;
    gint64 left = instance->asleep_since + m->refresh_seconds * G_TIME_SPAN_SECOND - g_get_monotonic_time();
    m->refresh_timer = g_timeout_add_seconds(MAX(left, 0) / G_TIME_SPAN_SECOND + 1, refresh, m);
}

/* An application that is refreshing may still finish. */
void appd_allow_refresh(Manager *m, gboolean allowed)
{
    if (m->no_refresh == !allowed) return;
    m->no_refresh = !allowed;
    plan_refresh(m);
}

/* It has nothing more to do, or can't be asked. What it has just sent still gets a moment to leave. */
void appd_refreshed(Instance *instance)
{
    if (instance->activity == APPD_REFRESHING) wake(instance, APPD_REFRESHING, 1);
}
