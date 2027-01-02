#include "user-entries.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define ENTRY_LIMIT 65536
#define GROUP "Desktop Entry"
#define MARKER "\nX-OpenWave-Generated=true\n"
#define CACHE "mimeinfo.cache"

char *user_entry_text(const char *original, const char *exec, const char *app_id, const char *const *opens, gboolean shown)
{
    GKeyFile *file = g_key_file_new();
    if (!g_key_file_load_from_data(file, original, -1, G_KEY_FILE_KEEP_TRANSLATIONS, NULL) || !g_key_file_has_group(file, GROUP)) {
        g_key_file_unref(file);
        return NULL;
    }
    /* Actions and D-Bus activation would start the program without appd. */
    char **groups = g_key_file_get_groups(file, NULL);
    for (char **group = groups; *group; ++group)
        if (strcmp(*group, GROUP)) g_key_file_remove_group(file, *group, NULL);
    g_strfreev(groups);
    static const char *const dropped[] = {"Actions", "DBusActivatable", "TryExec", "Path", "MimeType"};
    for (guint i = 0; i < G_N_ELEMENTS(dropped); ++i) g_key_file_remove_key(file, GROUP, dropped[i], NULL);
    g_key_file_set_string(file, GROUP, "Exec", exec);
    if (opens && *opens) g_key_file_set_string_list(file, GROUP, "MimeType", opens, g_strv_length((char **)opens));
    g_key_file_set_boolean(file, GROUP, "Terminal", FALSE);
    g_key_file_set_boolean(file, GROUP, "StartupNotify", FALSE);
    if (!shown) g_key_file_set_boolean(file, GROUP, "NoDisplay", TRUE);
    g_key_file_set_string(file, GROUP, "X-OpenWave-AppId", app_id);
    g_key_file_set_boolean(file, GROUP, "X-OpenWave-Generated", TRUE);
    gsize length = 0;
    char *text = g_key_file_to_data(file, &length, NULL);
    g_key_file_unref(file);
    if (length >= ENTRY_LIMIT) g_clear_pointer(&text, g_free);
    return text;
}

static int enter(int parent, const char *name, uid_t uid, gid_t gid)
{
    gboolean created = !mkdirat(parent, name, 0755);
    if (!created && errno != EEXIST) return -1;
    int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    if ((created && (fchown(fd, uid, gid) || fchmod(fd, 0755))) || fstat(fd, &st) || st.st_uid != uid) {
        close(fd);
        return -1;
    }
    return fd;
}

static char *read_entry(int directory, const char *name)
{
    int fd = openat(directory, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size > ENTRY_LIMIT) { close(fd); return NULL; }
    char *text = g_malloc0(ENTRY_LIMIT + 1);
    gsize length = 0;
    while (length < ENTRY_LIMIT) {
        ssize_t count = read(fd, text + length, ENTRY_LIMIT - length);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        length += count;
    }
    close(fd);
    return text;
}

static gboolean write_entry(int directory, const char *name, const char *text, uid_t uid, gid_t gid)
{
    char *temporary = g_strconcat(".", name, ".tmp", NULL);
    unlinkat(directory, temporary, 0);
    int fd = openat(directory, temporary, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    gsize length = strlen(text), written = 0;
    gboolean okay = fd >= 0;
    while (okay && written < length) {
        ssize_t count = write(fd, text + written, length - written);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) okay = FALSE;
        else written += count;
    }
    okay = okay && !fchown(fd, uid, gid) && !fchmod(fd, 0644) && !fsync(fd)
        && !renameat(directory, temporary, directory, name);
    if (fd >= 0) close(fd);
    if (!okay) unlinkat(directory, temporary, 0);
    g_free(temporary);
    return okay;
}

static gint compare_names(gconstpointer a, gconstpointer b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static GPtrArray *entry_names(int directory)
{
    GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
    int copy = openat(directory, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *stream = copy >= 0 ? fdopendir(copy) : NULL;
    if (!stream) { if (copy >= 0) close(copy); return names; }
    struct dirent *item;
    while ((item = readdir(stream)))
        if (item->d_name[0] != '.' && g_str_has_suffix(item->d_name, ".desktop")) g_ptr_array_add(names, g_strdup(item->d_name));
    closedir(stream);
    g_ptr_array_sort(names, compare_names);
    return names;
}

static gboolean remove_stale(int directory, GHashTable *entries)
{
    gboolean removed = FALSE;
    GPtrArray *names = entry_names(directory);
    for (guint i = 0; i < names->len; ++i) {
        const char *name = g_ptr_array_index(names, i);
        if (g_hash_table_contains(entries, name)) continue;
        char *text = read_entry(directory, name);
        if (text && strstr(text, MARKER)) removed |= !unlinkat(directory, name, 0);
        g_free(text);
    }
    g_ptr_array_unref(names);
    return removed;
}

static gint compare_types(gconstpointer a, gconstpointer b, gpointer data)
{
    (void)data;
    return strcmp(a, b);
}

/* What update-desktop-database would write. GLib finds the applications for a file type only through this list. */
static gboolean write_cache(int directory, uid_t uid, gid_t gid)
{
    GTree *types = g_tree_new_full(compare_types, NULL, g_free, NULL);
    GPtrArray *names = entry_names(directory);
    for (guint i = 0; i < names->len; ++i) {
        const char *name = g_ptr_array_index(names, i);
        char *text = read_entry(directory, name);
        GKeyFile *file = g_key_file_new();
        char **list = text && g_key_file_load_from_data(file, text, -1, G_KEY_FILE_NONE, NULL)
            ? g_key_file_get_string_list(file, GROUP, "MimeType", NULL, NULL) : NULL;
        for (char **type = list; type && *type; ++type) {
            if (!**type || strpbrk(*type, "=[]\n")) continue;
            GString *ids = g_tree_lookup(types, *type);
            if (!ids) g_tree_insert(types, g_strdup(*type), ids = g_string_new(NULL));
            g_string_append_printf(ids, "%s;", name);
        }
        g_strfreev(list);
        g_key_file_unref(file);
        g_free(text);
    }
    g_ptr_array_unref(names);
    GString *cache = g_string_new("[MIME Cache]\n");
    for (GTreeNode *node = g_tree_node_first(types); node; node = g_tree_node_next(node)) {
        GString *ids = g_tree_node_value(node);
        g_string_append_printf(cache, "%s=%s\n", (char *)g_tree_node_key(node), ids->str);
        g_string_free(ids, TRUE);
    }
    g_tree_unref(types);
    char *current = read_entry(directory, CACHE);
    gboolean okay = !g_strcmp0(current, cache->str) || write_entry(directory, CACHE, cache->str, uid, gid);
    g_free(current);
    g_string_free(cache, TRUE);
    return okay;
}

gboolean user_entries_sync(const char *home, uid_t uid, gid_t gid, GHashTable *entries)
{
    int directory = open(home, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    static const char *const parts[] = {".local", "share", "applications", NULL};
    for (guint i = 0; directory >= 0 && parts[i]; ++i) {
        int next = enter(directory, parts[i], uid, gid);
        close(directory);
        directory = next;
    }
    if (directory < 0) return FALSE;
    gboolean okay = TRUE, changed = FALSE;
    GHashTableIter iter;
    gpointer name, text;
    g_hash_table_iter_init(&iter, entries);
    while (g_hash_table_iter_next(&iter, &name, &text)) {
        struct stat st;
        gboolean exists = !fstatat(directory, name, &st, AT_SYMLINK_NOFOLLOW);
        char *current = exists ? read_entry(directory, name) : NULL;
        gboolean ours = !exists || (current && strstr(current, MARKER));
        if (ours && g_strcmp0(current, text)) { okay = write_entry(directory, name, text, uid, gid) && okay; changed = TRUE; }
        g_free(current);
    }
    changed |= remove_stale(directory, entries);
    if (changed || faccessat(directory, CACHE, F_OK, AT_SYMLINK_NOFOLLOW)) okay = write_cache(directory, uid, gid) && okay;
    close(directory);
    return okay;
}
