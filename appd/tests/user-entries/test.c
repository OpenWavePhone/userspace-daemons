#include "../../user-entries.h"
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define LAUNCHER "/System/Services/openwave-launch"

static GHashTable *table(void)
{
    return g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
}

static void add(GHashTable *entries, const char *id, const char *name)
{
    char *original = g_strdup_printf("[Desktop Entry]\nType=Application\nName=%s\nExec=/usr/bin/%s\n", name, id);
    char *exec = g_strconcat(LAUNCHER " ", id, NULL);
    const char *const opens[] = {"image/png", NULL};
    g_hash_table_insert(entries, g_strconcat(id, ".desktop", NULL), user_entry_text(original, exec, id, opens, TRUE));
    g_free(exec); g_free(original);
}

static char *contents(const char *directory, const char *name)
{
    char *path = g_build_filename(directory, name, NULL), *text = NULL;
    g_file_get_contents(path, &text, NULL, NULL);
    g_free(path);
    return text;
}

static void test_text(void)
{
    const char *original = "# From the package\n[Desktop Entry]\nType=Application\nName=Viewer\nName[de]=Betrachter\nIcon=viewer\n"
        "Exec=/usr/bin/viewer --new %U\nTryExec=viewer\nPath=/usr/share\nTerminal=true\nDBusActivatable=true\n"
        "MimeType=image/png;text/html;\nCategories=Graphics;Viewer;\nActions=window;\nX-OpenWave-AppId=com.openwave.settings\n\n"
        "[Desktop Action window]\nName=New window\nExec=/usr/bin/viewer --window\n";
    const char *const opens[] = {"image/png", NULL};
    char *text = user_entry_text(original, LAUNCHER " org.openwave.linux.viewer", "org.openwave.linux.viewer", opens, TRUE);
    g_assert_nonnull(strstr(text, "\nName=Viewer\nName[de]=Betrachter\nIcon=viewer\n"));
    g_assert_nonnull(strstr(text, "\nCategories=Graphics;Viewer;\n"));
    g_assert_nonnull(strstr(text, "\nExec=/System/Services/openwave-launch org.openwave.linux.viewer\n"));
    g_assert_nonnull(strstr(text, "\nMimeType=image/png;\n"));
    g_assert_nonnull(strstr(text, "\nX-OpenWave-AppId=org.openwave.linux.viewer\n"));
    g_assert_nonnull(strstr(text, "\nX-OpenWave-Generated=true\n"));
    /* Nothing may be left that starts the program itself. */
    g_assert_null(strstr(text, "/usr/bin/viewer"));
    g_assert_null(strstr(text, "DBusActivatable"));
    g_assert_null(strstr(text, "TryExec"));
    g_assert_null(strstr(text, "Terminal=true"));
    g_assert_null(strstr(text, "Desktop Action"));
    g_assert_null(strstr(text, "NoDisplay"));
    g_free(text);

    text = user_entry_text(original, LAUNCHER " org.openwave.linux.viewer", "org.openwave.linux.viewer", NULL, FALSE);
    g_assert_nonnull(strstr(text, "\nNoDisplay=true\n"));
    g_assert_null(strstr(text, "MimeType"));
    g_free(text);
    g_assert_null(user_entry_text("no entry", LAUNCHER " a", "a", NULL, TRUE));
}

static void test_sync(void)
{
    char *home = g_dir_make_tmp("user-entries-XXXXXX", NULL);
    char *directory = g_build_filename(home, ".local", "share", "applications", NULL);
    GHashTable *entries = table();
    add(entries, "org.example.one", "One");
    add(entries, "org.example.two", "Two");
    g_assert_true(user_entries_sync(home, getuid(), getgid(), entries));
    char *one = contents(directory, "org.example.one.desktop");
    g_assert_nonnull(one);
    g_assert_nonnull(strstr(one, "\nName=One\n"));

    char *own = g_build_filename(directory, "mine.desktop", NULL);
    g_assert_true(g_file_set_contents(own, "[Desktop Entry]\nName=Mine\nMimeType=image/png;text/plain;\n", -1, NULL));
    char *secret = g_build_filename(home, "secret", NULL);
    g_assert_true(g_file_set_contents(secret, "keep", -1, NULL));
    char *link = g_build_filename(directory, "org.example.linked.desktop", NULL);
    g_assert_cmpint(symlink(secret, link), ==, 0);

    g_hash_table_remove(entries, "org.example.two.desktop");
    add(entries, "org.example.linked", "Linked");
    g_hash_table_insert(entries, g_strdup("mine.desktop"), user_entry_text("[Desktop Entry]\nName=Taken\n", LAUNCHER " mine", "mine", NULL, TRUE));
    g_assert_true(user_entries_sync(home, getuid(), getgid(), entries));
    g_assert_null(contents(directory, "org.example.two.desktop"));
    char *mine = contents(directory, "mine.desktop");
    g_assert_cmpstr(mine, ==, "[Desktop Entry]\nName=Mine\nMimeType=image/png;text/plain;\n");
    char *cache = contents(directory, "mimeinfo.cache");
    g_assert_cmpstr(cache, ==, "[MIME Cache]\nimage/png=mine.desktop;org.example.one.desktop;\ntext/plain=mine.desktop;\n");
    g_free(cache);
    char *kept = contents(home, "secret");
    g_assert_cmpstr(kept, ==, "keep");
    g_assert_true(g_file_test(link, G_FILE_TEST_IS_SYMLINK));

    struct stat before, after;
    char *path = g_build_filename(directory, "org.example.one.desktop", NULL);
    g_assert_cmpint(stat(path, &before), ==, 0);
    g_assert_true(user_entries_sync(home, getuid(), getgid(), entries));
    g_assert_cmpint(stat(path, &after), ==, 0);
    g_assert_cmpint(before.st_ino, ==, after.st_ino);

    g_free(path); g_free(kept); g_free(mine); g_free(link); g_free(secret); g_free(own); g_free(one);
    g_hash_table_unref(entries);
    g_free(directory);
    g_free(home);
}

static void test_redirected_directory(void)
{
    char *home = g_dir_make_tmp("user-entries-XXXXXX", NULL);
    char *elsewhere = g_dir_make_tmp("user-entries-XXXXXX", NULL);
    char *local = g_build_filename(home, ".local", NULL);
    g_assert_cmpint(symlink(elsewhere, local), ==, 0);
    GHashTable *entries = table();
    add(entries, "org.example.one", "One");
    g_assert_false(user_entries_sync(home, getuid(), getgid(), entries));
    char *share = g_build_filename(elsewhere, "share", NULL);
    g_assert_false(g_file_test(share, G_FILE_TEST_EXISTS));
    g_free(share);
    g_hash_table_unref(entries);
    g_free(local); g_free(elsewhere); g_free(home);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/user-entries/text", test_text);
    g_test_add_func("/user-entries/sync", test_sync);
    g_test_add_func("/user-entries/redirected", test_redirected_directory);
    return g_test_run();
}
