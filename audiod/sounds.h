#pragma once

#include "clip.h"

#include <glib.h>

#define SOUNDS_NODE_NAME "openwave.sound"

struct pw_core;
typedef struct sounds sounds;

sounds *sounds_new(struct pw_core *core);
void sounds_free(sounds *self);
/* Plays a sound once. The same sound again within a moment is left out. */
gboolean sounds_play(sounds *self, const char *name, GError **error);
/* Plays a ringtone, which this takes over: again and again until sounds_stop_ringing, or once to try it. */
gboolean sounds_ring(sounds *self, clip *audio, gboolean loop, GError **error);
void sounds_stop_ringing(sounds *self);
