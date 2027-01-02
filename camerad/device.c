#define _GNU_SOURCE
#include "device.h"
#include <errno.h>
#include <fcntl.h>
#include <glib-unix.h>
#include <linux/videodev2.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define DEVICES "/sys/class/video4linux"
#define BUFFERS 4

struct Camera {
    int fd;
    guint watch, count;
    struct { guint8 *data; gsize size; } buffers[BUFFERS];
    CameraFrame frame;
    gpointer user;
};

static int control(int fd, unsigned long request, void *argument)
{
    int result;
    do result = ioctl(fd, request, argument); while (result < 0 && errno == EINTR);
    return result;
}

static void explain(GError **error, const char *what)
{
    int code = errno;
    g_set_error(error, G_IO_ERROR, g_io_error_from_errno(code), "%s: %s", what, g_strerror(code));
}

static int open_device(const char *id)
{
    g_autofree char *path = g_strconcat("/dev/", id, NULL);
    int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    struct v4l2_capability about = {0};
    if (fd < 0) return -1;
    if (control(fd, VIDIOC_QUERYCAP, &about)) { close(fd); return -1; }
    const guint32 abilities = about.capabilities & V4L2_CAP_DEVICE_CAPS ? about.device_caps : about.capabilities;
    if (!(abilities & V4L2_CAP_VIDEO_CAPTURE) || !(abilities & V4L2_CAP_STREAMING)) {
        close(fd); errno = ENODEV; return -1;
    }
    return fd;
}

static char *about_device(const char *id, const char *what)
{
    g_autofree char *path = g_build_filename(DEVICES, id, what, NULL);
    char *text = NULL;
    return g_file_get_contents(path, &text, NULL, NULL) ? g_strstrip(text) : NULL;
}

static guint number(const char *id) { return (guint)g_ascii_strtoull(id + strlen("video"), NULL, 10); }

static gboolean valid_id(const char *id)
{
    if (!g_str_has_prefix(id, "video") || !id[5] || strlen(id) > 10) return FALSE;
    for (const char *c = id + 5; *c; ++c) if (!g_ascii_isdigit(*c)) return FALSE;
    return TRUE;
}

static void info_free(gpointer data)
{
    CameraInfo *info = data;
    g_free(info->id); g_free(info->name); g_free(info);
}

static gint by_number(gconstpointer a, gconstpointer b)
{
    const CameraInfo *first = *(CameraInfo *const *)a, *second = *(CameraInfo *const *)b;
    return (gint)number(first->id) - (gint)number(second->id);
}

GPtrArray *camera_list(void)
{
    GPtrArray *found = g_ptr_array_new_with_free_func(info_free);
    GDir *devices = g_dir_open(DEVICES, 0, NULL);
    const char *id;
    while (devices && (id = g_dir_read_name(devices))) {
        /* A camera can have more devices, which don't send pictures. */
        g_autofree char *index = valid_id(id) ? about_device(id, "index") : NULL;
        if (g_strcmp0(index, "0")) continue;
        int fd = open_device(id);
        if (fd < 0) continue;
        close(fd);
        CameraInfo *info = g_new0(CameraInfo, 1);
        info->id = g_strdup(id);
        info->name = about_device(id, "name");
        if (!info->name || !g_utf8_validate(info->name, -1, NULL)) { g_free(info->name); info->name = g_strdup("Camera"); }
        g_ptr_array_add(found, info);
    }
    if (devices) g_dir_close(devices);
    g_ptr_array_sort(found, by_number);
    return found;
}

Camera *camera_open(const char *id, GError **error)
{
    int fd = -1;
    if (!valid_id(id)) errno = ENODEV;
    else fd = open_device(id);
    if (fd < 0) { explain(error, "The camera doesn't open"); return NULL; }
    Camera *camera = g_new0(Camera, 1);
    camera->fd = fd;
    return camera;
}

static double rate_of(int fd, guint32 format, guint width, guint height)
{
    struct v4l2_frmivalenum every = {.pixel_format = format, .width = width, .height = height};
    double best = 0;
    for (; !control(fd, VIDIOC_ENUM_FRAMEINTERVALS, &every); ++every.index) {
        const gboolean exact = every.type == V4L2_FRMIVAL_TYPE_DISCRETE;
        const struct v4l2_fract *time = exact ? &every.discrete : &every.stepwise.min;
        if (time->numerator) best = MAX(best, (double)time->denominator / time->numerator);
        if (!exact) break;
    }
    return best ? best : 30;
}

static const struct { guint32 code; CameraFormat format; } formats[] = {
    {V4L2_PIX_FMT_YUYV, FORMAT_YUYV}, {V4L2_PIX_FMT_NV12, FORMAT_NV12}, {V4L2_PIX_FMT_MJPEG, FORMAT_JPEG}, {V4L2_PIX_FMT_JPEG, FORMAT_JPEG},
};

void camera_modes(Camera *camera, CameraMode *view, CameraMode *still)
{
    GArray *modes = g_array_new(FALSE, TRUE, sizeof(CameraMode));
    struct v4l2_fmtdesc kind = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE};
    for (; !control(camera->fd, VIDIOC_ENUM_FMT, &kind); ++kind.index) {
        guint known = 0;
        while (known < G_N_ELEMENTS(formats) && formats[known].code != kind.pixelformat) ++known;
        if (known == G_N_ELEMENTS(formats)) continue;
        struct v4l2_frmsizeenum size = {.pixel_format = kind.pixelformat};
        for (; !control(camera->fd, VIDIOC_ENUM_FRAMESIZES, &size); ++size.index) {
            const gboolean exact = size.type == V4L2_FRMSIZE_TYPE_DISCRETE;
            CameraMode mode = {.format = formats[known].format, .width = exact ? size.discrete.width : size.stepwise.max_width,
                               .height = exact ? size.discrete.height : size.stepwise.max_height};
            mode.rate = rate_of(camera->fd, kind.pixelformat, mode.width, mode.height);
            if (mode.width >= 16 && mode.height >= 16 && mode.width <= 16384 && mode.height <= 16384) g_array_append_val(modes, mode);
            if (!exact) break;
        }
    }
    /* A camera that doesn't tell its sizes gets a usual one. camera_start takes what the camera makes of it. */
    if (!modes->len) {
        const CameraMode usual = {FORMAT_YUYV, 640, 480, 0, 30};
        g_array_append_val(modes, usual);
    }
    camera_choose((const CameraMode *)(gpointer)modes->data, modes->len, view, still);
    g_array_free(modes, TRUE);
}

static void release(Camera *camera)
{
    for (guint i = 0; i < camera->count; ++i)
        if (camera->buffers[i].data) munmap(camera->buffers[i].data, camera->buffers[i].size);
    memset(camera->buffers, 0, sizeof(camera->buffers));
    camera->count = 0;
    struct v4l2_requestbuffers none = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
    control(camera->fd, VIDIOC_REQBUFS, &none);
}

static gboolean ready(gint fd, GIOCondition condition, gpointer data)
{
    Camera *camera = data;
    struct v4l2_buffer buffer = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
    if (control(fd, VIDIOC_DQBUF, &buffer)) {
        if (!(condition & (G_IO_ERR | G_IO_HUP | G_IO_NVAL)) && (errno == EAGAIN || errno == EIO)) return G_SOURCE_CONTINUE;
        camera->watch = 0;
        camera->frame(NULL, 0, camera->user);
        return G_SOURCE_REMOVE;
    }
    if (buffer.index < camera->count && !(buffer.flags & V4L2_BUF_FLAG_ERROR)) {
        const guint8 *pixels = camera->buffers[buffer.index].data;
        const gsize size = MIN(buffer.bytesused, camera->buffers[buffer.index].size);
        const guint watch = camera->watch;
        camera->frame(pixels, size, camera->user);
        /* The picture may have been a reason to stop the camera or to change its mode. */
        if (camera->watch != watch) return G_SOURCE_REMOVE;
    }
    control(fd, VIDIOC_QBUF, &buffer);
    return G_SOURCE_CONTINUE;
}

gboolean camera_start(Camera *camera, CameraMode *mode, CameraFrame frame, gpointer user, GError **error)
{
    guint32 code = 0;
    for (guint i = 0; !code; ++i) if (formats[i].format == mode->format) code = formats[i].code;
    struct v4l2_format format = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE};
    format.fmt.pix.width = mode->width;
    format.fmt.pix.height = mode->height;
    format.fmt.pix.pixelformat = code;
    format.fmt.pix.field = V4L2_FIELD_ANY;
    if (control(camera->fd, VIDIOC_S_FMT, &format)) { explain(error, "The camera doesn't take this size"); return FALSE; }
    if (format.fmt.pix.pixelformat != code || !format.fmt.pix.width || !format.fmt.pix.height) {
        errno = ENOTSUP; explain(error, "The camera has another kind of picture"); return FALSE;
    }
    mode->width = format.fmt.pix.width;
    mode->height = format.fmt.pix.height;
    mode->stride = format.fmt.pix.bytesperline;
    struct v4l2_streamparm speed = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE};
    speed.parm.capture.timeperframe = (struct v4l2_fract){1000, (guint32)(mode->rate * 1000)};
    control(camera->fd, VIDIOC_S_PARM, &speed);

    struct v4l2_requestbuffers wanted = {.count = BUFFERS, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
    if (control(camera->fd, VIDIOC_REQBUFS, &wanted) || wanted.count < 2) { explain(error, "The camera is busy"); return FALSE; }
    camera->count = MIN(wanted.count, BUFFERS);
    for (guint i = 0; i < camera->count; ++i) {
        struct v4l2_buffer buffer = {.index = i, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
        void *data = MAP_FAILED;
        if (!control(camera->fd, VIDIOC_QUERYBUF, &buffer))
            data = mmap(NULL, buffer.length, PROT_READ, MAP_SHARED, camera->fd, buffer.m.offset);
        if (data != MAP_FAILED) {
            camera->buffers[i].data = data;
            camera->buffers[i].size = buffer.length;
        }
        if (data == MAP_FAILED || control(camera->fd, VIDIOC_QBUF, &buffer)) {
            explain(error, "The camera has no memory"); release(camera); return FALSE;
        }
    }
    int kind = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (control(camera->fd, VIDIOC_STREAMON, &kind)) { explain(error, "The camera doesn't start"); release(camera); return FALSE; }
    camera->frame = frame;
    camera->user = user;
    camera->watch = g_unix_fd_add(camera->fd, G_IO_IN | G_IO_ERR | G_IO_HUP, ready, camera);
    return TRUE;
}

void camera_stop(Camera *camera)
{
    int kind = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    /* ready() sees by the number that its watch is gone. */
    if (camera->watch) g_source_remove(camera->watch);
    camera->watch = 0;
    control(camera->fd, VIDIOC_STREAMOFF, &kind);
    release(camera);
}

void camera_close(Camera *camera)
{
    if (!camera) return;
    camera_stop(camera);
    close(camera->fd);
    g_free(camera);
}
