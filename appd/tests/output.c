/* output.c: the private output of an application, what is reported of it, and a storage folder that is a link */
#include "../process.c"

int main(void)
{
    GError *error = NULL;
    char *root = g_dir_make_tmp("appd-output-XXXXXX", &error);
    g_assert_no_error(error);
    char *cache = g_build_filename(root, "Cache", NULL);
    g_assert_cmpint(mkdir(cache, 0700), ==, 0);
    App app = {.id = "org.openwave.test"};
    Instance instance = {.app = &app, .data = root, .uid = getuid(), .pid = 123,
                         .output_fds = {-1, -1}};
    g_assert_true(prepare_output(&instance, &error));
    g_assert_no_error(error);
    for (guint i = 0; i < 2; ++i) {
        struct stat st;
        g_assert_cmpint(fstat(instance.output_fds[i], &st), ==, 0);
        g_assert_cmpuint(st.st_nlink, ==, 0);
        g_assert_cmpuint(st.st_mode & 0777, ==, 0600);
        g_assert_cmpuint(st.st_uid, ==, getuid());
    }
    GDir *directory = g_dir_open(cache, 0, &error);
    g_assert_no_error(error);
    g_assert_null(g_dir_read_name(directory));
    g_dir_close(directory);
    char fill[9000]; memset(fill, 'x', sizeof(fill));
    g_assert_cmpint(write(instance.output_fds[1], fill, sizeof(fill)), ==, sizeof(fill));
    const char *message = "\nforged-line\t\"quoted\"\n";
    g_assert_cmpint(write(instance.output_fds[1], message, strlen(message)), ==, strlen(message));
    collect_output(&instance);
    g_assert_cmpint(instance.output_fds[0], ==, -1);
    g_assert_cmpint(instance.output_fds[1], ==, -1);
    collect_output(&instance); /* idempotent cleanup */
    g_assert_cmpint(rmdir(cache), ==, 0);
    g_assert_cmpint(symlink("/tmp", cache), ==, 0);
    g_assert_false(prepare_output(&instance, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
    g_clear_error(&error);
    unlink(cache); rmdir(root); g_free(cache); g_free(root);
    return 0;
}
