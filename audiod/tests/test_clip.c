/* Reads real and damaged sound files. Give it the folder that holds ringtone, notification and ui. */
#include "../clip.h"

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <string.h>

static char *folder;

static void test_names(void)
{
    const char *good[] = {"ringtone/Ocean", "ui/lock", "notification/My sound_2-b"};
    const char *bad[] = {"", "Ocean", "ringtone/", "ringtone/../lock", "ringtone/a/b", "ui/lock.wav",
                         "/etc/passwd", "../ringtone/Ocean", "Ringtone/Ocean", "ringtone/Oc\nean", "Music/Ocean"};
    for (gsize i = 0; i < G_N_ELEMENTS(good); ++i)
        g_assert_true(clip_name_valid(good[i]));
    for (gsize i = 0; i < G_N_ELEMENTS(bad); ++i)
        g_assert_false(clip_name_valid(bad[i]));
    g_autofree char *longest = g_strnfill(64, 'a'), *longer = g_strnfill(65, 'a');
    g_autofree char *fits = g_strconcat("ui/", longest, NULL), *over = g_strconcat("ui/", longer, NULL);
    g_assert_true(clip_name_valid(fits));
    g_assert_false(clip_name_valid(over));
}

static clip *load(const void *data, gsize length, gint code)
{
    g_autofree char *path = g_build_filename(folder, "ui", "test.wav", NULL);
    g_assert_true(g_file_set_contents(path, data, (gssize)length, NULL));
    g_autoptr(GError) error = NULL;
    clip *self = clip_load(folder, "ui/test", &error);
    if (code < 0)
        g_assert_no_error(error);
    else
        g_assert_error(error, G_IO_ERROR, code);
    return self;
}

static void test_files(void)
{
    guint8 file[] = "RIFF\x34\0\0\0WAVELIST\x03\0\0\0abc\0fmt \x10\0\0\0\x01\0\x02\0\x80\xbb\0\0\0\xee\x02\0\x04\0\x10\0"
                    "data\x09\0\0\0\x01\0\x02\0\x03\0\x04\0\x05";
    gsize length = sizeof file - 1;
    clip *self = load(file, length, -1);
    g_assert_nonnull(self);
    g_assert_cmpuint(self->rate, ==, 48000);
    g_assert_cmpuint(self->channels, ==, 2);
    /* The ninth byte is half a sample. */
    g_assert_cmpuint(self->size, ==, 8);
    g_assert_cmpint(self->samples[3], ==, 4);
    clip *same = clip_ref(self);
    clip_unref(self);
    g_assert_cmpint(same->samples[0], ==, 1);
    clip_unref(same);

    for (gsize cut = 0; cut < length; ++cut)
        g_assert_null(load(file, cut, G_IO_ERROR_INVALID_DATA));
    /* format, channels, rate, sample size, and a chunk that claims to be longer than the file */
    const struct { gsize at; guint8 value; } damage[] = {{32, 3}, {34, 0}, {34, 3}, {36, 0}, {46, 8}, {51, 0xff}, {53, 0xff}};
    for (gsize i = 0; i < G_N_ELEMENTS(damage); ++i) {
        guint8 copy[sizeof file];
        memcpy(copy, file, sizeof file);
        copy[damage[i].at] = damage[i].value;
        if (damage[i].at == 36)
            copy[37] = 0;
        g_assert_null(load(copy, length, G_IO_ERROR_INVALID_DATA));
    }
    g_autoptr(GError) error = NULL;
    g_assert_null(clip_load(folder, "ui/missing", &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
}

static void test_shipped(gconstpointer data)
{
    const char *directories[] = {"ringtone", "notification", "ui"};
    guint count = 0;
    for (gsize i = 0; i < G_N_ELEMENTS(directories); ++i) {
        g_autofree char *path = g_build_filename(data, directories[i], NULL);
        g_autoptr(GDir) directory = g_dir_open(path, 0, NULL);
        const char *entry;
        while (directory && (entry = g_dir_read_name(directory))) {
            g_autofree char *stem = g_strndup(entry, strlen(entry) - strlen(".wav"));
            g_autofree char *name = g_build_filename(directories[i], stem, NULL);
            g_autoptr(GError) error = NULL;
            clip *self = clip_load(data, name, &error);
            g_assert_no_error(error);
            g_test_message("%s: %.2f s", name, (double)self->size / (self->rate * self->channels * 2));
            clip_unref(self);
            ++count;
        }
    }
    g_assert_cmpuint(count, >, 0);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    folder = g_dir_make_tmp("openwave-clip-XXXXXX", NULL);
    g_autofree char *ui = g_build_filename(folder, "ui", NULL);
    g_autofree char *leftover = g_build_filename(ui, "test.wav", NULL);
    g_mkdir(ui, 0700);
    g_test_add_func("/clip/names", test_names);
    g_test_add_func("/clip/files", test_files);
    for (int i = 1; i < argc; ++i) {
        g_autofree char *path = g_strdup_printf("/clip/shipped/%d", i);
        g_test_add_data_func(path, argv[i], test_shipped);
    }
    int result = g_test_run();
    g_unlink(leftover);
    g_rmdir(ui);
    g_rmdir(folder);
    g_free(folder);
    return result;
}
