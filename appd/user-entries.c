#include "user-entries.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define ENTRY_LIMIT 65536
#define MARKER "\nX-OpenWave-Generated=true\n"

static void append_value(GString *text, const char *value)
{
    for (const char *c = value; c && *c; ++c) {
        if ((unsigned char)*c < 32 || *c == 127) g_string_append_c(text, ' ');
        else if (*c == '\\') g_string_append(text, "\\\\");
        else g_string_append_c(text, *c);
    }
}

char *user_entry_text(const char *launcher, const char *app_id, const char *name, const char *icon)
{
    GString *text = g_string_new("[Desktop Entry]\nType=Application\nVersion=1.0\nName=");
    append_value(text, name && *name ? name : app_id);
    g_string_append_printf(text, "\nExec=%s %s\n", launcher, app_id);
    if (icon) {
        g_string_append(text, "Icon=");
        append_value(text, icon);
        g_string_append_c(text, '\n');
    }
    g_string_append_printf(text, "Terminal=false\nX-OpenWave-AppId=%s" MARKER, app_id);
    return g_string_free(text, FALSE);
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

static void remove_stale(int directory, GHashTable *entries)
{
    int copy = openat(directory, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *stream = copy >= 0 ? fdopendir(copy) : NULL;
    if (!stream) { if (copy >= 0) close(copy); return; }
    struct dirent *item;
    while ((item = readdir(stream))) {
        if (!g_str_has_suffix(item->d_name, ".desktop") || g_hash_table_contains(entries, item->d_name)) continue;
        char *text = read_entry(directory, item->d_name);
        if (text && strstr(text, MARKER)) unlinkat(directory, item->d_name, 0);
        g_free(text);
    }
    closedir(stream);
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
    gboolean okay = TRUE;
    GHashTableIter iter;
    gpointer name, text;
    g_hash_table_iter_init(&iter, entries);
    while (g_hash_table_iter_next(&iter, &name, &text)) {
        struct stat st;
        gboolean exists = !fstatat(directory, name, &st, AT_SYMLINK_NOFOLLOW);
        char *current = exists ? read_entry(directory, name) : NULL;
        gboolean ours = !exists || (current && strstr(current, MARKER));
        if (ours && g_strcmp0(current, text)) okay = write_entry(directory, name, text, uid, gid) && okay;
        g_free(current);
    }
    remove_stale(directory, entries);
    close(directory);
    return okay;
}
