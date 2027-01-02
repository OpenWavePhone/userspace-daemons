#pragma once
#include <gio/gio.h>

/* The pictures in the user's Pictures/Camera folder. Only files that this service has named count. */
void album_home(const char *home);
/* The name of the new file, and the file itself, for reading */
char *album_save(const guint8 *data, gsize length, int *file, GError **error);
GVariant *album_list(void);
int album_open(const char *name);
/* The whole path, or NULL if there is no such picture */
char *album_path(const char *name);
