#include "ringtones.h"

#include <errno.h>
#include <glib/gstdio.h>
#include <string.h>

#define FOLDER "ringtone"
#define MAX_ADDED 50
#define MAX_NAME_LENGTH 64

struct ringtones {
    char *shipped;
    char *added;
    char *choice; /* the file that holds the chosen name */
};

ringtones *ringtones_new(const char *shipped, const char *added)
{
    ringtones *self = g_new0(ringtones, 1);
    self->shipped = g_strdup(shipped);
    self->added = g_strdup(added);
    self->choice = g_build_filename(added, "chosen-ringtone", NULL);
    return self;
}

void ringtones_free(ringtones *self)
{
    if (!self)
        return;
    g_free(self->shipped);
    g_free(self->added);
    g_free(self->choice);
    g_free(self);
}

static gboolean valid(const char *name)
{
    g_autofree char *full = g_strconcat(FOLDER "/", name, NULL);
    return clip_name_valid(full);
}

static char *path_of(const char *directory, const char *name)
{
    return g_strdup_printf("%s/" FOLDER "/%s.wav", directory, name);
}

static gboolean exists(const char *directory, const char *name)
{
    g_autofree char *path = path_of(directory, name);
    return g_file_test(path, G_FILE_TEST_IS_REGULAR);
}

/* What somebody has as a ringtone is nobody else's business. The folder above has to be there. */
static gboolean make_folders(ringtones *self)
{
    g_autofree char *folder = g_build_filename(self->added, FOLDER, NULL);
    return (!g_mkdir(self->added, 0700) || errno == EEXIST) && (!g_mkdir(folder, 0700) || errno == EEXIST);
}

static int compare(gconstpointer a, gconstpointer b)
{
    return g_ascii_strcasecmp(*(char *const *)a, *(char *const *)b);
}

static GPtrArray *names_in(const char *directory)
{
    GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
    g_autofree char *path = g_build_filename(directory, FOLDER, NULL);
    g_autoptr(GDir) folder = g_dir_open(path, 0, NULL);
    const char *entry;
    while (folder && (entry = g_dir_read_name(folder))) {
        if (!g_str_has_suffix(entry, ".wav"))
            continue;
        g_autofree char *name = g_strndup(entry, strlen(entry) - 4);
        if (valid(name))
            g_ptr_array_add(names, g_steal_pointer(&name));
    }
    g_ptr_array_sort(names, compare);
    return names;
}

/* The one that was chosen, as long as it is still there. Otherwise the first one of the system. */
static char *chosen(ringtones *self)
{
    g_autofree char *name = NULL;
    if (g_file_get_contents(self->choice, &name, NULL, NULL) && valid(name)
            && (exists(self->shipped, name) || exists(self->added, name)))
        return g_steal_pointer(&name);
    g_autoptr(GPtrArray) shipped = names_in(self->shipped);
    if (shipped->len)
        return g_strdup(shipped->pdata[0]);
    g_autoptr(GPtrArray) added = names_in(self->added);
    return g_strdup(added->len ? added->pdata[0] : "");
}

GVariant *ringtones_state(ringtones *self)
{
    GVariantBuilder list;
    g_variant_builder_init(&list, G_VARIANT_TYPE("a(sb)"));
    const char *directories[] = {self->shipped, self->added};
    for (gsize i = 0; i < G_N_ELEMENTS(directories); ++i) {
        g_autoptr(GPtrArray) names = names_in(directories[i]);
        for (guint j = 0; j < names->len; ++j)
            g_variant_builder_add(&list, "(sb)", names->pdata[j], i == 1);
    }
    g_autofree char *current = chosen(self);
    return g_variant_new("(sa(sb))", current, &list);
}

static char *free_name(ringtones *self, const char *wanted)
{
    if (!exists(self->shipped, wanted) && !exists(self->added, wanted))
        return g_strdup(wanted);
    for (guint number = 2; number <= MAX_ADDED + 2; ++number) {
        g_autofree char *ending = g_strdup_printf(" %u", number);
        g_autofree char *name = g_strdup_printf("%.*s%s", (int)(MAX_NAME_LENGTH - strlen(ending)), wanted, ending);
        if (!exists(self->shipped, name) && !exists(self->added, name))
            return g_steal_pointer(&name);
    }
    return NULL;
}

char *ringtones_add(ringtones *self, const char *name, const void *wav, gsize length, GError **error)
{
    if (!valid(name)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Not a sound name");
        return NULL;
    }
    clip *audio = clip_parse(wav, length);
    if (!audio) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "%s is not a 16-bit WAV file", name);
        return NULL;
    }
    clip_unref(audio);
    g_autoptr(GPtrArray) added = names_in(self->added);
    g_autofree char *final = added->len < MAX_ADDED ? free_name(self, name) : NULL;
    if (!final) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE, "There are already %d added ringtones", MAX_ADDED);
        return NULL;
    }
    g_autofree char *path = path_of(self->added, final);
    if (!make_folders(self) || !g_file_set_contents_full(path, wav, (gssize)length,
            G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE, 0600, NULL)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "The ringtone could not be saved");
        return NULL;
    }
    return g_steal_pointer(&final);
}

gboolean ringtones_remove(ringtones *self, const char *name, GError **error)
{
    if (!valid(name) || !exists(self->added, name)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "There is no added ringtone called %s", name);
        return FALSE;
    }
    g_autofree char *path = path_of(self->added, name);
    if (g_unlink(path)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "The ringtone could not be removed");
        return FALSE;
    }
    return TRUE;
}

gboolean ringtones_choose(ringtones *self, const char *name, GError **error)
{
    if (!valid(name) || (!exists(self->shipped, name) && !exists(self->added, name))) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "There is no ringtone called %s", name);
        return FALSE;
    }
    if (!make_folders(self) || !g_file_set_contents_full(self->choice, name, -1,
            G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE, 0600, NULL)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "The choice could not be saved");
        return FALSE;
    }
    return TRUE;
}

clip *ringtones_load(ringtones *self, const char *name, GError **error)
{
    g_autofree char *current = name && *name ? g_strdup(name) : chosen(self);
    if (!*current) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "There is no ringtone yet");
        return NULL;
    }
    g_autofree char *full = g_strconcat(FOLDER "/", current, NULL);
    return clip_load(valid(current) && exists(self->added, current) ? self->added : self->shipped, full, error);
}
