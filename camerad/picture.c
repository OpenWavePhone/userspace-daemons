#include "picture.h"
#include <math.h>
#include <setjmp.h>
#include <stdio.h>
#include <jpeglib.h>
#include <string.h>

#define QUALITY 92

static guint8 byte(int value) { return (guint8)CLAMP(value, 0, 255); }

static void put(guint8 *out, int y, int u, int v)
{
    const int light = (y - 16) * 298 + 128, blue = u - 128, red = v - 128;
    out[0] = byte((light + 516 * blue) >> 8);
    out[1] = byte((light - 100 * blue - 208 * red) >> 8);
    out[2] = byte((light + 409 * red) >> 8);
    out[3] = 0xff;
}

static void from_yuyv(const guint8 *data, guint stride, guint width, guint height, guint8 *out)
{
    for (guint y = 0; y < height; ++y, data += stride)
        for (guint x = 0; x + 1 < width; x += 2, out += 8) {
            const guint8 *pair = data + x * 2;
            put(out, pair[0], pair[1], pair[3]);
            put(out + 4, pair[2], pair[1], pair[3]);
        }
}

static void from_nv12(const guint8 *data, guint stride, guint width, guint height, guint8 *out)
{
    const guint8 *colours = data + (gsize)stride * height;
    for (guint y = 0; y < height; ++y)
        for (guint x = 0; x < width; ++x, out += 4) {
            const guint8 *colour = colours + (gsize)(y / 2) * stride + (x & ~1u);
            put(out, data[(gsize)y * stride + x], colour[0], colour[1]);
        }
}

typedef struct { struct jpeg_error_mgr manager; jmp_buf back; } Failure;
static void give_up(j_common_ptr jpeg) { longjmp(((Failure *)jpeg->err)->back, 1); }
static void say_nothing(j_common_ptr jpeg) { (void)jpeg; }

static struct jpeg_error_mgr *quiet(Failure *failure)
{
    jpeg_std_error(&failure->manager);
    failure->manager.error_exit = give_up;
    failure->manager.output_message = say_nothing;
    return &failure->manager;
}

static gboolean from_jpeg(const guint8 *data, gsize size, guint width, guint height, guint8 *out)
{
    struct jpeg_decompress_struct jpeg;
    Failure failure;
    jpeg.err = quiet(&failure);
    jpeg_create_decompress(&jpeg);
    if (setjmp(failure.back)) { jpeg_destroy_decompress(&jpeg); return FALSE; }
    jpeg_mem_src(&jpeg, data, size);
    gboolean okay = jpeg_read_header(&jpeg, TRUE) == JPEG_HEADER_OK && jpeg.image_width == width && jpeg.image_height == height;
    if (okay) {
        jpeg.out_color_space = JCS_EXT_BGRX;
        jpeg.dct_method = JDCT_IFAST;
        jpeg_start_decompress(&jpeg);
        while (jpeg.output_scanline < height) {
            JSAMPROW row = out + (gsize)jpeg.output_scanline * width * PICTURE_BYTES;
            jpeg_read_scanlines(&jpeg, &row, 1);
        }
        jpeg_finish_decompress(&jpeg);
    }
    jpeg_destroy_decompress(&jpeg);
    return okay;
}

gboolean picture_convert(const CameraMode *mode, const guint8 *data, gsize size, guint8 *out)
{
    const guint width = mode->width, height = mode->height;
    if (mode->format == FORMAT_JPEG) return from_jpeg(data, size, width, height, out);
    const guint least = mode->format == FORMAT_YUYV ? width * 2 : width, stride = MAX(mode->stride, least);
    const gsize needed = (gsize)stride * (mode->format == FORMAT_YUYV ? height : height + (height + 1) / 2);
    if (size < needed || width % 2) return FALSE;
    (mode->format == FORMAT_YUYV ? from_yuyv : from_nv12)(data, stride, width, height, out);
    return TRUE;
}

void picture_curve(double light, guint8 curve[256])
{
    const double power = exp2(-light);
    for (int i = 0; i < 256; ++i) curve[i] = (guint8)lround(255 * pow(i / 255.0, power));
}

void picture_apply(const guint8 curve[256], guint8 *pixels, gsize count)
{
    for (guint8 *end = pixels + count * PICTURE_BYTES; pixels < end; pixels += PICTURE_BYTES) {
        pixels[0] = curve[pixels[0]];
        pixels[1] = curve[pixels[1]];
        pixels[2] = curve[pixels[2]];
    }
}

double picture_measure(const guint8 *pixels, guint width, guint height, double x, double y, double light)
{
    const int half = (int)MAX(MIN(width, height) / 10, 1), across = (int)(x * width), down = (int)(y * height);
    guint64 sum = 0, count = 0;
    for (int row = MAX(down - half, 0); row < MIN(down + half, (int)height); ++row)
        for (int column = MAX(across - half, 0); column < MIN(across + half, (int)width); ++column, ++count) {
            const guint8 *pixel = pixels + ((gsize)row * width + column) * PICTURE_BYTES;
            sum += pixel[0] * 29u + pixel[1] * 150u + pixel[2] * 77u;
        }
    const double seen = count ? sum / (count * 65280.0) : 0.45;
    /* As it was before this light, and then the power that makes it 0.45 */
    const double before = CLAMP(pow(seen, exp2(light)), 0.01, 0.99);
    return CLAMP(-log2(log(0.45) / log(before)), -1, 1);
}

guint8 *picture_crop(const guint8 *pixels, guint width, guint height, double aspect, double zoom,
                     guint *new_width, guint *new_height)
{
    guint w = width, h = height;
    if (aspect < (double)width / height) w = (guint)CLAMP(lround(height * aspect), 1, width);
    else h = (guint)CLAMP(lround(width / aspect), 1, height);
    guint8 *out = g_malloc((gsize)w * h * PICTURE_BYTES), *to = out;
    *new_width = w;
    *new_height = h;
    if (zoom <= 1) {
        const guint8 *from = pixels + ((gsize)((height - h) / 2) * width + (width - w) / 2) * PICTURE_BYTES;
        for (guint y = 0; y < h; ++y, from += (gsize)width * PICTURE_BYTES, to += (gsize)w * PICTURE_BYTES)
            memcpy(to, from, (gsize)w * PICTURE_BYTES);
        return out;
    }
    /* Between four pixels each time, in 1/256 of a pixel */
    const double left = (width - w / zoom) / 2, top = (height - h / zoom) / 2;
    for (guint y = 0; y < h; ++y) {
        const int down = (int)CLAMP((top + (y + 0.5) / zoom - 0.5) * 256, 0, (height - 1) * 256.0);
        const guint8 *upper = pixels + (gsize)(down >> 8) * width * PICTURE_BYTES;
        const guint8 *lower = (guint)(down >> 8) + 1 < height ? upper + (gsize)width * PICTURE_BYTES : upper;
        for (guint x = 0; x < w; ++x, to += PICTURE_BYTES) {
            const int across = (int)CLAMP((left + (x + 0.5) / zoom - 0.5) * 256, 0, (width - 1) * 256.0);
            const gsize a = (gsize)(across >> 8) * PICTURE_BYTES;
            const gsize b = (guint)(across >> 8) + 1 < width ? a + PICTURE_BYTES : a;
            for (int part = 0; part < 3; ++part) {
                const int over = upper[a + part] * (256 - (across & 255)) + upper[b + part] * (across & 255);
                const int under = lower[a + part] * (256 - (across & 255)) + lower[b + part] * (across & 255);
                to[part] = (guint8)((over * (256 - (down & 255)) + under * (down & 255) + 32768) >> 16);
            }
            to[3] = 0xff;
        }
    }
    return out;
}

guint8 *picture_encode(const guint8 *pixels, guint width, guint height, gsize *length)
{
    struct jpeg_compress_struct jpeg;
    Failure failure;
    unsigned char *memory = NULL;
    unsigned long size = 0;
    jpeg.err = quiet(&failure);
    jpeg_create_compress(&jpeg);
    if (setjmp(failure.back)) { jpeg_destroy_compress(&jpeg); return NULL; }
    jpeg_mem_dest(&jpeg, &memory, &size);
    jpeg.image_width = width;
    jpeg.image_height = height;
    jpeg.input_components = PICTURE_BYTES;
    jpeg.in_color_space = JCS_EXT_BGRX;
    jpeg_set_defaults(&jpeg);
    jpeg_set_quality(&jpeg, QUALITY, TRUE);
    jpeg_start_compress(&jpeg, TRUE);
    while (jpeg.next_scanline < height) {
        JSAMPROW row = (JSAMPROW)pixels + (gsize)jpeg.next_scanline * width * PICTURE_BYTES;
        jpeg_write_scanlines(&jpeg, &row, 1);
    }
    jpeg_finish_compress(&jpeg);
    jpeg_destroy_compress(&jpeg);
    *length = size;
    return memory;
}
