#ifndef APPD_USER_ENTRIES_H
#define APPD_USER_ENTRIES_H

#include <glib.h>
#include <sys/types.h>

G_BEGIN_DECLS

char *user_entry_text(const char *launcher, const char *app_id, const char *name, const char *icon);
gboolean user_entries_sync(const char *home, uid_t uid, gid_t gid, GHashTable *entries);

G_END_DECLS
#endif
