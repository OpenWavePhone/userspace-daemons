#pragma once

#include "clip.h"

#include <gio/gio.h>

/*
 * The ringtones to choose from: the ones that came with the system in /System/Sounds, which nobody
 * can change, and the ones that were added in Settings, which live in /Data/System/Sounds.
 */
#define ADDED_SOUNDS_DIRECTORY "/Data/System/Sounds"

typedef struct ringtones ringtones;

ringtones *ringtones_new(const char *shipped, const char *added);
void ringtones_free(ringtones *self);
/* (sa(sb)): the chosen one, then every name and whether it was added. */
GVariant *ringtones_state(ringtones *self);
/* Returns the name it got, which differs from the wanted one if that is taken. */
char *ringtones_add(ringtones *self, const char *name, const void *wav, gsize length, GError **error);
gboolean ringtones_remove(ringtones *self, const char *name, GError **error);
gboolean ringtones_choose(ringtones *self, const char *name, GError **error);
/* Without a name, the chosen one. */
clip *ringtones_load(ringtones *self, const char *name, GError **error);
