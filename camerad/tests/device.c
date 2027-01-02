/* device.c: a camera for the tests. Its left half is red and its right half is blue, and the top tenth is black.
 * Files in $CAMERA_HOME say what happens to it: "none" when there is no camera, "gone" when somebody pulls it out. */
#include "../device.h"
#include "../picture.h"
#include <stdlib.h>
#include <string.h>

struct Camera { CameraMode mode; CameraFrame frame; gpointer user; guint timer; };

static gboolean told(const char *what)
{
    g_autofree char *path = g_build_filename(g_getenv("CAMERA_HOME"), what, NULL);
    return g_file_test(path, G_FILE_TEST_EXISTS);
}

static void info_free(gpointer data) { CameraInfo *info = data; g_free(info->id); g_free(info->name); g_free(info); }

GPtrArray *camera_list(void)
{
    GPtrArray *list = g_ptr_array_new_with_free_func(info_free);
    for (guint i = 0; i < 2 && !told("none"); ++i) {
        CameraInfo *info = g_new0(CameraInfo, 1);
        info->id = g_strdup(i ? "video2" : "video0");
        info->name = g_strdup(i ? "Small camera" : "Test camera");
        g_ptr_array_add(list, info);
    }
    return list;
}

static const CameraMode modes[] = {{FORMAT_YUYV, 320, 240, 0, 30}, {FORMAT_YUYV, 640, 480, 0, 5}, {FORMAT_YUYV, 160, 120, 0, 30}};
static gboolean small;

Camera *camera_open(const char *id, GError **error)
{
    if (told("none") || (strcmp(id, "video0") && strcmp(id, "video2"))) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "no such camera");
        return NULL;
    }
    small = !strcmp(id, "video2");
    return g_new0(Camera, 1);
}

void camera_close(Camera *camera) { if (camera) { camera_stop(camera); g_free(camera); } }

void camera_modes(Camera *camera, CameraMode *view, CameraMode *still)
{
    (void)camera;
    camera_choose(small ? modes + 2 : modes, small ? 1 : 2, view, still);
}

static gboolean picture(gpointer data)
{
    Camera *camera = data;
    if (told("gone")) { camera->timer = 0; camera->frame(NULL, 0, camera->user); return G_SOURCE_REMOVE; }
    const guint width = camera->mode.width, height = camera->mode.height, timer = camera->timer;
    guint8 *pixels = g_malloc((gsize)camera->mode.stride * height);
    for (guint y = 0; y < height; ++y)
        for (guint x = 0; x < width; x += 2) {
            const guint8 red[] = {81, 90, 81, 240}, blue[] = {41, 240, 41, 110}, black[] = {16, 128, 16, 128};
            memcpy(pixels + (gsize)y * camera->mode.stride + x * 2, y < height / 10 ? black : x < width / 2 ? red : blue, 4);
        }
    camera->frame(pixels, (gsize)camera->mode.stride * height, camera->user);
    g_free(pixels);
    return camera->timer == timer ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}

gboolean camera_start(Camera *camera, CameraMode *mode, CameraFrame frame, gpointer user, GError **error)
{
    (void)error;
    mode->stride = mode->width * 2 + 32;
    *camera = (Camera){*mode, frame, user, 0};
    camera->timer = g_timeout_add(20, picture, camera);
    return TRUE;
}

void camera_stop(Camera *camera)
{
    if (camera->timer) g_source_remove(camera->timer);
    camera->timer = 0;
}
