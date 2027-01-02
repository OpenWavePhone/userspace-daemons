#include "device.h"

#define VIEW_PIXELS (1280 * 960)
#define VIEW_RATE 14.5
#define STILL_PIXELS (4096 * 3072)

static guint pixels(const CameraMode *mode) { return mode->width * mode->height; }

static gboolean better(const CameraMode *mode, const CameraMode *than)
{
    if (pixels(mode) != pixels(than)) return pixels(mode) > pixels(than);
    if (mode->format != than->format && (mode->format == FORMAT_JPEG || than->format == FORMAT_JPEG))
        return than->format == FORMAT_JPEG && mode->rate >= VIEW_RATE;
    return mode->rate > than->rate;
}

/* The view has to move smoothly, so it takes the largest size that still does. A picture takes the largest of all. */
void camera_choose(const CameraMode *modes, guint count, CameraMode *view, CameraMode *still)
{
    const CameraMode *smooth = NULL, *fastest = NULL, *largest = NULL;
    for (guint i = 0; i < count; ++i) {
        const CameraMode *mode = &modes[i];
        if (pixels(mode) <= VIEW_PIXELS && mode->rate >= VIEW_RATE && (!smooth || better(mode, smooth))) smooth = mode;
        if (!fastest || mode->rate > fastest->rate
            || (mode->rate == fastest->rate && pixels(mode) < pixels(fastest))) fastest = mode;
        if (pixels(mode) <= STILL_PIXELS && (!largest || better(mode, largest))) largest = mode;
    }
    *view = *(smooth ? smooth : fastest);
    *still = largest && pixels(largest) > pixels(view) ? *largest : *view;
}
