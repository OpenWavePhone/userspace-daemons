/* background.c: applications off the screen sleep, wake and refresh. Folders with a few files stand in for their control groups. */
#include "../appd.h"
#include <fcntl.h>
#include <glib/gstdio.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

static char *root;
static Instance *asked;
static guint questions;
void appd_ask_to_refresh(Instance *instance, guint milliseconds)
{
    g_assert_cmpuint(milliseconds, >, 1000);
    asked = instance; ++questions;
}

/* What appd reports, by application and event */
static GString *reports;
void appd_trace(int severity, const char *code, const char *launch, const char *app, const char *stage,
    const char *status, gint64 since, guint process, const char *message)
{
    (void)severity; (void)launch; (void)stage; (void)since; (void)process;
    g_string_append_printf(reports, "%s %s %s: %s\n", app + strlen("org.example."), code + strlen("app.background."), status, message);
}

static void put(Instance *instance, const char *name, const char *text)
{
    g_autofree char *path = g_build_filename(instance->cgroup, name, NULL);
    g_assert_true(g_file_set_contents(path, text, -1, NULL));
}
static gboolean says(Instance *instance, const char *name, const char *text)
{
    g_autofree char *path = g_build_filename(instance->cgroup, name, NULL), *contents = NULL;
    return g_file_get_contents(path, &contents, NULL, NULL) && !strcmp(contents, text);
}
static gboolean frozen(Instance *instance)
{
    return says(instance, "cgroup.freeze", "1");
}

static Instance *add(Manager *m, const char *id, gboolean refreshes, gboolean windowless)
{
    Instance *instance = g_new0(Instance, 1);
    instance->manager = m; instance->app = g_new0(App, 1);
    instance->app->id = g_strdup(id); instance->app->background_refresh = refreshes; instance->app->windowless = windowless;
    instance->cgroup = g_build_filename(root, id, NULL);
    g_assert_cmpint(g_mkdir(instance->cgroup, 0700), ==, 0);
    put(instance, "cgroup.freeze", "0"); put(instance, "cgroup.events", "populated 1\nfrozen 1\n");
    put(instance, "cgroup.procs", "");
    g_ptr_array_add(m->instances, instance);
    appd_started(instance);
    return instance;
}

enum { SIZE = 20 << 20 };
static gboolean resident(char *memory)
{
    static unsigned char pages[SIZE / 4096];
    gsize page = (gsize)sysconf(_SC_PAGESIZE), count = 0;
    g_assert_cmpint(mincore(memory, SIZE, pages), ==, 0);
    for (gsize i = 0; i < SIZE / page; ++i) count += pages[i] & 1;
    return count > SIZE / page / 2;
}
static gsize own_bytes(void)
{
    g_autofree char *text = NULL;
    g_assert_true(g_file_get_contents("/proc/self/status", &text, NULL, NULL));
    return g_ascii_strtoull(strstr(text, "\nRssAnon:") + strlen("\nRssAnon:"), NULL, 10) << 10;
}
static char *memory(int flags, int file)
{
    char *memory = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, flags, file, 0);
    g_assert_true(memory != MAP_FAILED);
    return memory;
}

static gboolean over(gpointer data)
{
    *(gboolean *)data = TRUE;
    return G_SOURCE_REMOVE;
}
static void pass(guint milliseconds)
{
    gboolean done = FALSE;
    g_timeout_add(milliseconds, over, &done);
    while (!done) g_main_context_iteration(NULL, TRUE);
}
/* The clock only counts whole seconds. */
static void await(Instance *instance, const char *activity)
{
    for (int i = 0; i < 60 && strcmp(appd_activity(instance), activity); ++i) pass(100);
    g_assert_cmpstr(appd_activity(instance), ==, activity);
}
static void show(Manager *m, const char *id)
{
    char *ids[] = {(char *)id, NULL};
    appd_set_on_screen(m, ids);
}

int main(void)
{
    reports = g_string_new(NULL);
    root = g_dir_make_tmp("appd-background-XXXXXX", NULL);
    Manager m = {.instances = g_ptr_array_new(), .finish_seconds = 1, .refresh_seconds = 3};
    Instance *notes = add(&m, "org.example.notes", FALSE, FALSE), *mail = add(&m, "org.example.mail", TRUE, FALSE),
        *unseen = add(&m, "org.example.unseen", FALSE, TRUE);

    /* The test itself stands in for the process of the mail application. Whether the kernel can push something out here
     * depends on its version and on swap. */
    g_autofree char *self = g_strdup_printf("%d\n", getpid());
    put(mail, "cgroup.procs", self);
    char *data = memory(MAP_PRIVATE | MAP_ANONYMOUS, -1), *shared = memory(MAP_SHARED | MAP_ANONYMOUS, -1);
    memset(data, 7, SIZE); memset(shared, 7, SIZE);
    g_autofree char *name = g_build_filename(root, "library", NULL);
    g_assert_true(g_file_set_contents(name, data, SIZE, NULL));
    int file = open(name, O_RDONLY);
    char *text = memory(MAP_PRIVATE, file);
    for (gsize i = 0; i < SIZE; i += 4096) g_assert_cmpint(((volatile char *)text)[i], ==, 7);
    struct iovec first = {data, SIZE};
    gsize full = own_bytes();
    int process = (int)syscall(SYS_pidfd_open, getpid(), 0);
    gboolean can_push_out = syscall(SYS_process_madvise, process, &first, 1, MADV_PAGEOUT, 0) > 0 && own_bytes() < full - SIZE / 2;
    memset(data, 7, SIZE);

    /* Without a word from the shell, nobody knows what the user sees. */
    pass(1500);
    g_assert_false(frozen(notes) || frozen(mail) || frozen(unseen));

    show(&m, "org.example.notes");
    g_assert_cmpstr(appd_activity(notes), ==, "on-screen");
    g_assert_cmpstr(appd_activity(mail), ==, "finishing");
    g_assert_false(frozen(mail));
    await(mail, "asleep");
    g_assert_true(frozen(mail) && !frozen(notes) && !frozen(unseen));
    pass(300);
    g_assert_true(g_str_has_prefix(reports->str, "mail sleep asleep: Application sleeps\nmail memory reclaimed: Memory of 1 processes from "));
    /* Its data is gone from memory, and what others could use is still there. */
    g_assert_true(resident(shared) && resident(text));
    if (can_push_out) g_assert_cmpuint(own_bytes(), <, full - SIZE / 2);
    for (gsize i = 0; i < SIZE; i += 4096) g_assert_cmpint(data[i], ==, 7);

    /* It looks for news, and sleeps again when it has nothing more to do. */
    await(mail, "refreshing");
    g_assert_true(asked == mail);
    g_assert_false(frozen(mail));
    g_assert_true(g_str_has_suffix(reports->str, "\nmail wake refreshing: Application is awake\n"));
    appd_refreshed(mail);
    await(mail, "asleep");
    g_assert_true(frozen(mail));
    g_assert_cmpuint(questions, ==, 1);

    /* Back on the screen at once. The other one is only away for a moment. */
    show(&m, "org.example.mail");
    g_assert_false(frozen(mail));
    g_assert_cmpstr(appd_activity(notes), ==, "finishing");
    show(&m, "org.example.notes");
    await(mail, "asleep");
    g_assert_true(frozen(mail) && !frozen(notes));

    /* The user doesn't want that, and then wants it after all. */
    appd_allow_refresh(&m, FALSE);
    pass(4500);
    g_assert_cmpstr(appd_activity(mail), ==, "asleep");
    g_assert_true(frozen(mail) && asked == mail);
    g_assert_cmpuint(questions, ==, 1);
    appd_allow_refresh(&m, TRUE);
    await(mail, "refreshing");
    g_assert_cmpuint(questions, ==, 2);
    appd_refreshed(mail);
    await(mail, "asleep");

    /* Somebody wants something from it. */
    mail->app->background_refresh = FALSE;
    appd_wake(mail);
    g_assert_false(frozen(mail));
    await(mail, "asleep");
    g_assert_true(frozen(mail));

    /* One that has to end doesn't fall asleep over it. */
    mail->stopping = TRUE;
    appd_wake(mail);
    pass(2200);
    g_assert_false(frozen(mail));
    mail->stopping = FALSE;

    /* The phone is locked: nothing is on the screen. Then the shell is gone. */
    char *nothing[] = {NULL};
    appd_wake(mail);
    appd_set_on_screen(&m, nothing);
    await(mail, "asleep");
    await(notes, "asleep");
    g_assert_true(frozen(mail) && frozen(notes) && !frozen(unseen));
    appd_set_on_screen(&m, NULL);
    g_assert_false(frozen(mail) || frozen(notes));
    pass(2200);
    g_assert_false(frozen(mail) || frozen(notes));
    g_assert_cmpuint(questions, ==, 2);

    /* Without control over its group, an application just goes on. */
    g_autofree char *group = g_build_filename(notes->cgroup, "cgroup.freeze", NULL);
    g_unlink(group);
    show(&m, "org.example.mail");
    pass(2200);
    g_assert_cmpstr(appd_activity(notes), ==, "finishing");
    for (guint i = 0; i < m.instances->len; ++i) appd_forget(g_ptr_array_index(m.instances, i));
    puts("PASS applications off the screen");
    return 0;
}
