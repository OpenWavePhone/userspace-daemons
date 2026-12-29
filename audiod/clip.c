#include "clip.h"

#include <gio/gio.h>
#include <string.h>

#define MAX_FILE_BYTES (16u * 1024 * 1024)
#define MAX_NAME_LENGTH 64
#define FORMAT_PCM 1

gboolean clip_name_valid(const char *name)
{
    static const char *const folders[] = {"ringtone/", "notification/", "ui/"};
    for (gsize i = 0; i < G_N_ELEMENTS(folders); ++i) {
        if (!g_str_has_prefix(name, folders[i]))
            continue;
        const char *file = name + strlen(folders[i]);
        gsize length = strlen(file);
        /* No dots and no slashes, so a name cannot lead out of its folder. */
        for (const char *c = file; *c; ++c)
            if (!g_ascii_isalnum(*c) && !strchr(" -_", *c))
                return FALSE;
        return length > 0 && length <= MAX_NAME_LENGTH;
    }
    return FALSE;
}

static guint32 number32(const guint8 *data)
{
    guint32 value;
    memcpy(&value, data, sizeof value);
    return GUINT32_FROM_LE(value);
}

static guint16 number16(const guint8 *data)
{
    guint16 value;
    memcpy(&value, data, sizeof value);
    return GUINT16_FROM_LE(value);
}

static void clip_clear(gpointer data)
{
    g_free(((clip *)data)->samples);
}

clip *clip_parse(const void *file, gsize length)
{
    const guint8 *data = file;
    if (length < 12 || length > MAX_FILE_BYTES || memcmp(data, "RIFF", 4) || memcmp(data + 8, "WAVE", 4))
        return NULL;
    guint32 rate = 0;
    guint16 channels = 0;
    for (gsize at = 12; length - at >= 8;) {
        const guint8 *chunk = data + at + 8;
        gsize size = number32(data + at + 4);
        if (size > length - at - 8)
            return NULL;
        if (!memcmp(data + at, "fmt ", 4)) {
            if (size < 16 || number16(chunk) != FORMAT_PCM || number16(chunk + 14) != 16)
                return NULL;
            channels = number16(chunk + 2);
            rate = number32(chunk + 4);
            if (channels < 1 || channels > 2 || rate < 8000 || rate > 96000)
                return NULL;
        } else if (!memcmp(data + at, "data", 4)) {
            gsize frame = channels * sizeof(gint16);
            if (!frame || size < frame)
                return NULL;
            clip *self = g_atomic_rc_box_new0(clip);
            self->size = size - size % frame;
            self->samples = g_memdup2(chunk, self->size);
            self->rate = rate;
            self->channels = channels;
#if G_BYTE_ORDER == G_BIG_ENDIAN
            for (gsize i = 0; i < self->size / sizeof(gint16); ++i)
                self->samples[i] = GINT16_FROM_LE(self->samples[i]);
#endif
            return self;
        }
        /* Chunks start at even offsets. */
        gsize next = at + 8 + size + (size & 1);
        if (next > length)
            return NULL;
        at = next;
    }
    return NULL;
}

clip *clip_load(const char *directory, const char *name, GError **error)
{
    if (!clip_name_valid(name)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Not a sound name");
        return NULL;
    }
    g_autofree char *path = g_strdup_printf("%s/%s.wav", directory, name);
    g_autoptr(GMappedFile) file = g_mapped_file_new(path, FALSE, NULL);
    if (!file) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "There is no sound called %s", name);
        return NULL;
    }
    clip *self = clip_parse(g_mapped_file_get_contents(file), g_mapped_file_get_length(file));
    if (!self)
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "%s is not a 16-bit WAV file", name);
    return self;
}

clip *clip_ref(clip *self)
{
    return g_atomic_rc_box_acquire(self);
}

void clip_unref(clip *self)
{
    g_atomic_rc_box_release_full(self, clip_clear);
}
