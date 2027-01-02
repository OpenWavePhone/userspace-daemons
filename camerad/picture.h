#pragma once
#include "device.h"

#define PICTURE_BYTES 4

/* A picture of the camera as 32-bit XRGB, with width * 4 bytes in a line. FALSE: the data is damaged or too short. */
gboolean picture_convert(const CameraMode *mode, const guint8 *data, gsize size, guint8 *out);

/* Light goes from -1 to 1. The curve keeps black and white, so nothing gets lost at the ends. */
void picture_curve(double light, guint8 curve[256]);
void picture_apply(const guint8 curve[256], guint8 *pixels, gsize count);
/* The light that gives the middle of this place a normal brightness, when the picture has been made with this light */
double picture_measure(const guint8 *pixels, guint width, guint height, double x, double y, double light);

/* The middle of the picture with this aspect (width / height), enlarged by zoom */
guint8 *picture_crop(const guint8 *pixels, guint width, guint height, double aspect, double zoom,
                     guint *new_width, guint *new_height);
/* free() the result. */
guint8 *picture_encode(const guint8 *pixels, guint width, guint height, gsize *length);
