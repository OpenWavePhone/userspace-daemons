#ifndef APPD_USER_ENTRIES_H
#define APPD_USER_ENTRIES_H

#include <glib.h>
#include <sys/types.h>

G_BEGIN_DECLS

/* The same entry, but started through appd. opens lists the types and schemes that appd can pass on. */
char *user_entry_text(const char *original, const char *exec, const char *app_id, const char *const *opens, gboolean shown);
gboolean user_entries_sync(const char *home, uid_t uid, gid_t gid, GHashTable *entries);

G_END_DECLS
#endif
