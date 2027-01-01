/* pictures.c: makes pictures for the test and looks at them
     pictures draw FILE KIND WIDTH HEIGHT COLORS [down]   stripes in these colors, like ff0000,00ff00, next to each other or one below the other
       The kinds: png, alpha (half transparent), gray, palette, sixteen, linear (16 bits of light instead of sRGB), jpeg,
       progressive, gray-jpeg and cmyk-jpeg
     pictures look FILE X Y      the size, and the color at this place */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>
#include <png.h>

static unsigned colors[8], stripes;

static void color_at(unsigned place, unsigned size, unsigned char out[3])
{
    unsigned color = colors[(unsigned long)place * stripes / size];
    out[0] = color >> 16; out[1] = color >> 8; out[2] = color;
}

static void draw_png(FILE *file, const char *kind, unsigned width, unsigned height, int down)
{
    int alpha = !strcmp(kind, "alpha"), gray = !strcmp(kind, "gray"), palette = !strcmp(kind, "palette"), linear = !strcmp(kind, "linear");
    int sixteen = linear || !strcmp(kind, "sixteen");
    int bytes = alpha ? 4 : sixteen ? 2 : gray || palette ? 1 : 3;
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    png_infop info = png_create_info_struct(png);
    if (setjmp(png_jmpbuf(png))) exit(1);
    png_init_io(png, file);
    png_set_compression_level(png, 1);
    png_set_filter(png, 0, PNG_FILTER_NONE);
    png_set_user_limits(png, 100000, 100000);
    png_set_IHDR(png, info, width, height, sixteen ? 16 : 8,
        alpha ? PNG_COLOR_TYPE_RGB_ALPHA : palette ? PNG_COLOR_TYPE_PALETTE : gray || sixteen ? PNG_COLOR_TYPE_GRAY : PNG_COLOR_TYPE_RGB,
        PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_color entry;
    color_at(0, 1, &entry.red);
    if (palette) png_set_PLTE(png, info, &entry, 1);
    if (linear) png_set_gAMA_fixed(png, info, PNG_FP_1);
    png_write_info(png, info);
    unsigned char *row = calloc(width, bytes);
    for (unsigned y = 0; y < height; ++y) {
        for (unsigned x = 0; x < width && !palette; ++x) {
            unsigned char color[3];
            color_at(down ? y : x, down ? height : width, color);
            memcpy(row + (size_t)x * bytes, color, bytes < 3 ? bytes : 3);
            if (alpha) row[(size_t)x * 4 + 3] = 128;
        }
        png_write_row(png, row);
    }
    png_write_end(png, info);
    png_destroy_write_struct(&png, &info);
    free(row);
}

static void draw_jpeg(FILE *file, const char *kind, unsigned width, unsigned height, int down)
{
    struct jpeg_compress_struct jpeg;
    struct jpeg_error_mgr errors;
    int bytes = !strcmp(kind, "cmyk-jpeg") ? 4 : !strcmp(kind, "gray-jpeg") ? 1 : 3;
    jpeg.err = jpeg_std_error(&errors);
    jpeg_create_compress(&jpeg);
    jpeg_stdio_dest(&jpeg, file);
    jpeg.image_width = width;
    jpeg.image_height = height;
    jpeg.input_components = bytes;
    jpeg.in_color_space = bytes == 4 ? JCS_CMYK : bytes == 1 ? JCS_GRAYSCALE : JCS_RGB;
    jpeg_set_defaults(&jpeg);
    jpeg_set_quality(&jpeg, 92, TRUE);
    if (!strcmp(kind, "progressive")) jpeg_simple_progression(&jpeg);
    jpeg_start_compress(&jpeg, TRUE);
    unsigned char *row = calloc(width, bytes);
    for (unsigned y = 0; y < height; ++y) {
        for (unsigned x = 0; x < width; ++x) {
            unsigned char color[3];
            color_at(down ? y : x, down ? height : width, color);
            memcpy(row + (size_t)x * bytes, color, bytes < 3 ? bytes : 3);
        }
        jpeg_write_scanlines(&jpeg, &row, 1);
    }
    jpeg_finish_compress(&jpeg);
    jpeg_destroy_compress(&jpeg);
    free(row);
}

static int look(const char *path, unsigned x, unsigned y)
{
    png_image image = {.version = PNG_IMAGE_VERSION};
    if (!png_image_begin_read_from_file(&image, path)) { puts(image.message); return 1; }
    image.format = PNG_FORMAT_RGB;
    unsigned char *pixels = malloc(PNG_IMAGE_SIZE(image));
    if (!png_image_finish_read(&image, NULL, pixels, 0, NULL) || x >= image.width || y >= image.height) { puts(image.message); return 1; }
    unsigned char *pixel = pixels + 3 * ((size_t)y * image.width + x);
    printf("%ux%u %u %u %u\n", image.width, image.height, pixel[0], pixel[1], pixel[2]);
    free(pixels);
    return 0;
}

int main(int count, char **words)
{
    if (count == 5 && !strcmp(words[1], "look")) return look(words[2], atoi(words[3]), atoi(words[4]));
    if (count < 7 || strcmp(words[1], "draw")) return 2;
    for (char *color = strtok(words[6], ","); color && stripes < 8; color = strtok(NULL, ",")) colors[stripes++] = strtoul(color, NULL, 16);
    FILE *file = fopen(words[2], "wb");
    if (!file || !stripes) return 1;
    (strstr(words[3], "jpeg") || !strcmp(words[3], "progressive") ? draw_jpeg : draw_png)(file, words[3], atoi(words[4]), atoi(words[5]), count > 7);
    return fclose(file) ? 1 : 0;
}
