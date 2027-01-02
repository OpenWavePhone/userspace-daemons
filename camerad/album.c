#define _GNU_SOURCE
#include "album.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MOST_PICTURES 5000

static char *home;

void album_home(const char *path) { g_free(home); home = g_strdup(path); }

/* IMG_20270102_225012.jpg, and IMG_20270102_225012_2.jpg for the second one in the same second */
static gboolean valid_name(const char *name)
{
    static const char shape[] = "IMG_00000000_000000";
    for (guint i = 0; shape[i]; ++i, ++name)
        if (shape[i] == '0' ? !g_ascii_isdigit(*name) : *name != shape[i]) return FALSE;
    if (*name == '_') {
        guint digits = 0;
        while (g_ascii_isdigit(*++name)) ++digits;
        if (!digits || digits > 3) return FALSE;
    }
    return !strcmp(name, ".jpg");
}

/* Without links on the way, so that pictures can't end up in another place */
static int open_folder(gboolean create)
{
    static const char *const parts[] = {"Pictures", "Camera"};
    int folder = open(home, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    for (guint i = 0; folder >= 0 && i < G_N_ELEMENTS(parts); ++i) {
        int next = -1;
        if (!create || !mkdirat(folder, parts[i], 0700) || errno == EEXIST)
            next = openat(folder, parts[i], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        const int code = errno;
        close(folder);
        errno = code;
        folder = next;
    }
    return folder;
}

static gboolean write_all(int file, const guint8 *data, gsize length)
{
    while (length) {
        ssize_t count = write(file, data, length);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return FALSE;
        data += count;
        length -= (gsize)count;
    }
    return !fdatasync(file);
}

char *album_save(const guint8 *data, gsize length, int *file, GError **error)
{
    /* Nobody sees half a picture: the file gets its name when it is complete. */
    static const char unfinished[] = ".unfinished";
    int folder = open_folder(TRUE), out = -1;
    g_autofree char *name = NULL;
    *file = -1;
    if (folder >= 0) {
        unlinkat(folder, unfinished, 0);
        out = openat(folder, unfinished, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    }
    gboolean okay = out >= 0 && write_all(out, data, length);
    if (out >= 0 && close(out)) okay = FALSE;
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    g_autofree char *stamp = now ? g_date_time_format(now, "IMG_%Y%m%d_%H%M%S") : NULL;
    for (guint number = 1; okay && stamp && *file < 0 && number <= 999; ++number) {
        g_free(name);
        name = number == 1 ? g_strconcat(stamp, ".jpg", NULL) : g_strdup_printf("%s_%u.jpg", stamp, number);
        if (!renameat2(folder, unfinished, folder, name, RENAME_NOREPLACE))
            *file = openat(folder, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        else if (errno == EEXIST) continue;
        if (*file < 0) break;
    }
    if (*file < 0) {
        const int code = errno;
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(code), "%s", code == ENOSPC || code == EDQUOT
            ? "There is no space left for pictures" : "The picture could not be saved");
        if (out >= 0) unlinkat(folder, unfinished, 0);
    }
    if (folder >= 0) close(folder);
    return *file < 0 ? NULL : g_steal_pointer(&name);
}

typedef struct { char *name; gint64 time; } Picture;
static void picture_free(gpointer data) { g_free(((Picture *)data)->name); g_free(data); }

static gint newest_first(gconstpointer a, gconstpointer b)
{
    const Picture *first = *(Picture *const *)a, *second = *(Picture *const *)b;
    if (first->time != second->time) return first->time > second->time ? -1 : 1;
    return -strverscmp(first->name, second->name);
}

GVariant *album_list(void)
{
    g_autoptr(GPtrArray) pictures = g_ptr_array_new_with_free_func(picture_free);
    int folder = open_folder(FALSE);
    DIR *entries = folder >= 0 ? fdopendir(folder) : NULL;
    struct dirent *entry;
    while (entries && pictures->len < MOST_PICTURES && (entry = readdir(entries))) {
        struct stat info;
        if (!valid_name(entry->d_name) || fstatat(folder, entry->d_name, &info, AT_SYMLINK_NOFOLLOW) || !S_ISREG(info.st_mode)) continue;
        Picture *picture = g_new0(Picture, 1);
        picture->name = g_strdup(entry->d_name);
        picture->time = (gint64)info.st_mtim.tv_sec * 1000 + info.st_mtim.tv_nsec / 1000000;
        g_ptr_array_add(pictures, picture);
    }
    if (entries) closedir(entries);
    else if (folder >= 0) close(folder);
    g_ptr_array_sort(pictures, newest_first);
    GVariantBuilder list;
    g_variant_builder_init(&list, G_VARIANT_TYPE("a(sx)"));
    for (guint i = 0; i < pictures->len; ++i) {
        const Picture *picture = pictures->pdata[i];
        g_variant_builder_add(&list, "(sx)", picture->name, picture->time);
    }
    return g_variant_builder_end(&list);
}

int album_open(const char *name)
{
    int folder = valid_name(name) ? open_folder(FALSE) : -1;
    if (folder < 0) return -1;
    int file = openat(folder, name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    struct stat info;
    close(folder);
    if (file >= 0 && (fstat(file, &info) || !S_ISREG(info.st_mode))) { close(file); return -1; }
    return file;
}

char *album_path(const char *name)
{
    int file = album_open(name);
    if (file < 0) return NULL;
    close(file);
    return g_build_filename(home, "Pictures", "Camera", name, NULL);
}
