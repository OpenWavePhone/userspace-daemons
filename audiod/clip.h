#pragma once

#include <glib.h>

#define SOUNDS_DIRECTORY "/System/Sounds"

/* One WAV file, read into memory so that playing it never waits for the disk. */
typedef struct clip {
    gint16 *samples;
    gsize size; /* in bytes, always whole frames */
    guint32 rate;
    guint32 channels;
} clip;

/* A name is "ringtone/Ocean": one of the three folders and a file name without ".wav". */
gboolean clip_name_valid(const char *name);
/* NULL if it is not a 16-bit WAV file with one or two channels. */
clip *clip_parse(const void *file, gsize length);
clip *clip_load(const char *directory, const char *name, GError **error);
clip *clip_ref(clip *self);
void clip_unref(clip *self);
