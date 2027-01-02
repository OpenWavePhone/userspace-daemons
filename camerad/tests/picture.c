/* picture.c: how the service reads the camera's pictures, and what it makes of them */
#include "../picture.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define W 64
#define H 48

static void near(const guint8 *pixel, int red, int green, int blue, int distance)
{
    if (abs(pixel[2] - red) <= distance && abs(pixel[1] - green) <= distance && abs(pixel[0] - blue) <= distance && pixel[3] == 0xff) return;
    g_error("%d %d %d instead of %d %d %d", pixel[2], pixel[1], pixel[0], red, green, blue);
}
static const guint8 *at(const guint8 *pixels, guint width, guint x, guint y) { return pixels + (y * width + x) * 4; }

static void formats(void)
{
    guint8 out[W * H * 4], yuyv[(W * 2 + 10) * H], nv12[(W + 6) * H * 3 / 2];
    const int stride = W * 2 + 10, flat = W + 6;
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; x += 2) {
            const guint8 red[] = {81, 90, 81, 240}, white[] = {235, 128, 235, 128};
            memcpy(yuyv + y * stride + x * 2, x < W / 2 ? red : white, 4);
            nv12[y * flat + x] = nv12[y * flat + x + 1] = x < W / 2 ? 81 : 235;
            guint8 *colour = nv12 + H * flat + y / 2 * flat + x;
            colour[0] = x < W / 2 ? 90 : 128;
            colour[1] = x < W / 2 ? 240 : 128;
        }
    const CameraMode first = {FORMAT_YUYV, W, H, (guint)stride, 30}, second = {FORMAT_NV12, W, H, (guint)flat, 30}, third = {FORMAT_JPEG, W, H, 0, 30};
    g_assert_true(picture_convert(&first, yuyv, sizeof(yuyv), out));
    near(at(out, W, 5, 5), 255, 0, 0, 2);
    near(at(out, W, W - 5, H - 1), 255, 255, 255, 1);
    g_assert_false(picture_convert(&first, yuyv, sizeof(yuyv) - 1, out));
    memset(out, 0, sizeof(out));
    g_assert_true(picture_convert(&second, nv12, sizeof(nv12), out));
    near(at(out, W, 5, H - 1), 255, 0, 0, 2);
    near(at(out, W, W - 1, 0), 255, 255, 255, 1);
    g_assert_false(picture_convert(&second, nv12, sizeof(nv12) - 1, out));

    gsize length = 0;
    guint8 *jpeg = picture_encode(out, W, H, &length), back[W * H * 4];
    g_assert_cmpint(length, >, 200);
    g_assert_true(picture_convert(&third, jpeg, length, back));
    near(at(back, W, 5, 5), 255, 0, 0, 6);
    near(at(back, W, W - 5, 5), 255, 255, 255, 6);
    const CameraMode other = {FORMAT_JPEG, W, H + 8, 0, 30};
    g_assert_false(picture_convert(&other, jpeg, length, back));
    g_assert_false(picture_convert(&third, jpeg, 20, back));
    g_assert_false(picture_convert(&third, (const guint8 *)"nothing", 7, back));
    free(jpeg);
}

static void crops(void)
{
    guint8 pixels[W * H * 4];
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const guint8 pixel[] = {(guint8)(x * 4), (guint8)(y * 4), 0, 0xff};
            memcpy(pixels + (y * W + x) * 4, pixel, 4);
        }
    guint w, h;
    guint8 *out = picture_crop(pixels, W, H, 1, 1, &w, &h);
    g_assert_cmpuint(w, ==, H);
    g_assert_cmpuint(h, ==, H);
    near(at(out, w, 0, 0), 0, 0, 8 * 4, 0);
    near(at(out, w, w - 1, h - 1), 0, (H - 1) * 4, (W - 9) * 4, 0);
    g_free(out);
    out = picture_crop(pixels, W, H, 2, 1, &w, &h);
    g_assert_cmpuint(w, ==, W);
    g_assert_cmpuint(h, ==, W / 2);
    near(at(out, w, 0, 0), 0, 8 * 4, 0, 0);
    g_free(out);
    /* The middle half, as large as before */
    out = picture_crop(pixels, W, H, (double)W / H, 2, &w, &h);
    g_assert_cmpuint(w, ==, W);
    g_assert_cmpuint(h, ==, H);
    near(at(out, w, 0, 0), 0, H, W, 2);
    near(at(out, w, W / 2, H / 2), 0, H / 2 * 4, W / 2 * 4, 2);
    near(at(out, w, W - 1, H - 1), 0, H * 3 - 4, W * 3 - 4, 3);
    g_free(out);
    out = picture_crop(pixels, W, H, 0.001, 8, &w, &h);
    g_assert_cmpuint(w, ==, 1);
    g_assert_cmpuint(h, ==, H);
    g_free(out);
}

static void lights(void)
{
    guint8 curve[256], pixels[W * H * 4];
    picture_curve(0, curve);
    for (int i = 0; i < 256; ++i) g_assert_cmpuint(curve[i], ==, i);
    for (double light = -1; light <= 1; light += 0.5) {
        picture_curve(light, curve);
        g_assert_cmpuint(curve[0], ==, 0);
        g_assert_cmpuint(curve[255], ==, 255);
        for (int i = 1; i < 256; ++i) g_assert_cmpuint(curve[i], >=, curve[i - 1]);
        if (light != 0) g_assert_true(light > 0 ? curve[100] > 105 : curve[100] < 95);
    }
    /* A dark place gets brighter and a bright one darker, no matter which light there was before. */
    for (int tone = 40; tone <= 215; tone += 175)
        for (double before = -1; before <= 1; before += 1) {
            for (int i = 0; i < W * H * 4; ++i) pixels[i] = i % 4 == 3 ? 0xff : (guint8)tone;
            picture_curve(before, curve);
            picture_apply(curve, pixels, W * H);
            g_assert_cmpuint(pixels[3], ==, 0xff);
            const double light = picture_measure(pixels, W, H, 0.5, 0.5, before);
            g_assert_true(tone < 100 ? light > 0.5 : light < -0.5);
        }
    g_assert_cmpfloat(fabs(picture_measure(pixels, W, H, 0, 1, 0)), <=, 1);
}

static void choices(void)
{
    const CameraMode modes[] = {
        {FORMAT_YUYV, 640, 480, 0, 30}, {FORMAT_YUYV, 1920, 1080, 0, 5}, {FORMAT_JPEG, 640, 480, 0, 60},
        {FORMAT_JPEG, 1280, 720, 0, 30}, {FORMAT_YUYV, 1280, 720, 0, 10}, {FORMAT_JPEG, 1920, 1080, 0, 30}, {FORMAT_JPEG, 8000, 6000, 0, 1}};
    CameraMode view, still;
    camera_choose(modes, G_N_ELEMENTS(modes), &view, &still);
    g_assert_cmpuint(view.width, ==, 1280);
    g_assert_cmpint(view.format, ==, FORMAT_JPEG);
    g_assert_cmpuint(still.width, ==, 1920);
    camera_choose(modes, 1, &view, &still);
    g_assert_cmpuint(still.width, ==, 640);
    camera_choose(modes + 1, 1, &view, &still);
    g_assert_cmpuint(view.width, ==, 1920);
    camera_choose(modes, 3, &view, &still);
    g_assert_cmpuint(view.width, ==, 640);
    g_assert_cmpint(view.format, ==, FORMAT_YUYV);
    g_assert_cmpuint(still.width, ==, 1920);
}

int main(void)
{
    formats();
    crops();
    lights();
    choices();
    return 0;
}
