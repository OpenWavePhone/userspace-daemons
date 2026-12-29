/* Adds, chooses and removes ringtones in a temporary folder. */
#include "../ringtones.h"

#include <glib/gstdio.h>
#include <string.h>

static const guint8 sound[] = "RIFF\x28\0\0\0WAVEfmt \x10\0\0\0\x01\0\x01\0\x80\xbb\0\0\0\x77\x01\0\x02\0\x10\0"
                              "data\x04\0\0\0\x01\0\x02";
static char *shipped, *added;

static void ship(const char *name)
{
    g_autofree char *path = g_strdup_printf("%s/ringtone/%s.wav", shipped, name);
    g_assert_true(g_file_set_contents(path, (const char *)sound, sizeof sound, NULL));
}

static void check(ringtones *self, const char *expected)
{
    g_autoptr(GVariant) state = g_variant_ref_sink(ringtones_state(self));
    g_autofree char *text = g_variant_print(state, FALSE);
    g_assert_cmpstr(text, ==, expected);
}

static void add(ringtones *self, const char *name, const char *expected)
{
    g_autoptr(GError) error = NULL;
    g_autofree char *got = ringtones_add(self, name, sound, sizeof sound, &error);
    g_assert_no_error(error);
    g_assert_cmpstr(got, ==, expected);
}

static void test_ringtones(void)
{
    ringtones *self = ringtones_new(shipped, added);
    g_autoptr(GError) error = NULL;
    check(self, "('', [])");
    g_assert_null(ringtones_load(self, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
    g_clear_error(&error);

    add(self, "Song", "Song");
    check(self, "('Song', [('Song', true)])");
    ship("Waves");
    ship("Bells");
    check(self, "('Bells', [('Bells', false), ('Waves', false), ('Song', true)])");
    g_assert_true(ringtones_choose(self, "Song", &error));
    check(self, "('Song', [('Bells', false), ('Waves', false), ('Song', true)])");
    add(self, "Song", "Song 2");
    add(self, "Waves", "Waves 2");
    g_autofree char *longest = g_strnfill(64, 'a'), *shorter = g_strnfill(62, 'a');
    g_autofree char *second = g_strconcat(shorter, " 2", NULL);
    add(self, longest, longest);
    add(self, longest, second);

    /* It survives a restart. */
    ringtones_free(self);
    self = ringtones_new(shipped, added);
    clip *audio = ringtones_load(self, "", &error);
    g_assert_no_error(error);
    g_assert_cmpuint(audio->size, ==, 4);
    clip_unref(audio);

    /* The chosen one is gone, so the first one of the system rings. */
    g_assert_true(ringtones_remove(self, "Song", &error));
    check(self, "('Bells', [('Bells', false), ('Waves', false), "
                "('aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa 2', true), "
                "('aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa', true), "
                "('Song 2', true), ('Waves 2', true)])");
    ringtones_free(self);
}

static void test_refusals(void)
{
    ringtones *self = ringtones_new(shipped, added);
    const char *bad[] = {"", "../x", "a/b", "x.wav", ".hidden"};
    for (gsize i = 0; i < G_N_ELEMENTS(bad); ++i) {
        g_autoptr(GError) adding = NULL, choosing = NULL, removing = NULL;
        g_assert_null(ringtones_add(self, bad[i], sound, sizeof sound, &adding));
        g_assert_error(adding, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
        g_assert_false(ringtones_choose(self, bad[i], &choosing));
        g_assert_error(choosing, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
        g_assert_false(ringtones_remove(self, bad[i], &removing));
        g_assert_error(removing, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
    }
    /* The ones of the system stay, and only sound is taken. */
    g_autoptr(GError) error = NULL;
    ship("Bells");
    g_assert_false(ringtones_remove(self, "Bells", &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
    g_clear_error(&error);
    g_assert_null(ringtones_add(self, "Text", "not a sound", 11, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
    g_clear_error(&error);
    g_autofree char *name = NULL;
    for (guint i = 0; i < 60 && !error; ++i) {
        g_free(name);
        name = ringtones_add(self, "Many", sound, sizeof sound, &error);
    }
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE);
    ringtones_free(self);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_autofree char *root = g_dir_make_tmp("openwave-ringtones-XXXXXX", NULL);
    shipped = g_build_filename(root, "system", NULL);
    added = g_build_filename(root, "data", NULL);
    g_autofree char *folder = g_build_filename(shipped, "ringtone", NULL);
    g_mkdir_with_parents(folder, 0700);
    g_test_add_func("/ringtones/library", test_ringtones);
    g_test_add_func("/ringtones/refusals", test_refusals);
    int result = g_test_run();
    const char *left[] = {shipped, added};
    for (gsize i = 0; i < G_N_ELEMENTS(left); ++i) {
        g_autofree char *inner = g_build_filename(left[i], "ringtone", NULL);
        g_autoptr(GDir) directory = g_dir_open(inner, 0, NULL);
        const char *entry;
        while (directory && (entry = g_dir_read_name(directory))) {
            g_autofree char *path = g_build_filename(inner, entry, NULL);
            g_unlink(path);
        }
        g_rmdir(inner);
        g_autofree char *choice = g_build_filename(left[i], "chosen-ringtone", NULL);
        g_unlink(choice);
        g_rmdir(left[i]);
    }
    g_rmdir(root);
    return result;
}
