#pragma once
#include <gio/gio.h>

/* The camera itself. device.c talks to the kernel; the tests have a camera of their own instead. */
typedef struct Camera Camera;
typedef enum { FORMAT_YUYV, FORMAT_NV12, FORMAT_JPEG } CameraFormat;
typedef struct { CameraFormat format; guint width, height, stride; double rate; } CameraMode;
typedef struct { char *id, *name; } CameraInfo;
/* data is NULL when the camera is gone. Only then may this close the camera; it may always stop and start it. */
typedef void (*CameraFrame)(const guint8 *data, gsize size, gpointer user);

GPtrArray *camera_list(void);
Camera *camera_open(const char *id, GError **error);
void camera_close(Camera *camera);
/* The modes for the view and for pictures, which are often the same one */
void camera_modes(Camera *camera, CameraMode *view, CameraMode *still);
/* mode may get a smaller size and another stride: the ones the camera has really taken. */
gboolean camera_start(Camera *camera, CameraMode *mode, CameraFrame frame, gpointer user, GError **error);
void camera_stop(Camera *camera);

/* Chooses out of all modes of a camera. */
void camera_choose(const CameraMode *modes, guint count, CameraMode *view, CameraMode *still);
