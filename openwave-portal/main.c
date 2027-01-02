#include <OpenWave/OpenWaveXml.h>
#include <OpenWave/OpenWaveIdentity.h>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <pwd.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/fsuid.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <linux/openat2.h>
#include <dirent.h>

#define DIRECTORY_STORE "/var/lib/openwave-portal/directories.ini"
#define BUS "org.openwave.portal"
#define PATH "/org/openwave/portal/FileChooser"
#define IFACE "org.openwave.portal.FileChooser"
#define ERROR_PREFIX "org.openwave.portal.Error."

enum { PENDING, SELECTED, CANCELLED, FAILED };
typedef struct {
    char *id, *sender, *mode, *title, *muted_title, *primary_title;
    char *root, *initial, *suggested, *parent;
    char *application, *request_identifier, *error;
    char **mime_types;
    GPtrArray *paths;
    guint uid, user_uid, pid, status;
    char *permission_owner, *lease;
    gboolean authorizing;
    gboolean image_sources, gallery_loaded;
    char *image_source;
    GHashTable *gallery;
} Request;
typedef struct {
    GDBusConnection *bus;
    GMainLoop *loop;
    GQueue *requests;
    char *backend_sender;
    char *root_prefix;
    char *backend_executable;
    gboolean test_mode;
} Service;

static void request_free(Request *request)
{
    g_free(request->permission_owner); g_free(request->lease);
    g_free(request->id); g_free(request->sender); g_free(request->mode);
    g_free(request->title); g_free(request->muted_title);
    g_free(request->primary_title); g_free(request->root); g_free(request->initial);
    g_free(request->suggested); g_free(request->parent);
    g_free(request->application); g_free(request->request_identifier);
    g_free(request->error); g_strfreev(request->mime_types);
    g_free(request->image_source);
    if (request->gallery) g_hash_table_unref(request->gallery);
    g_ptr_array_free(request->paths, TRUE);
    g_free(request);
}

static void fail(GDBusMethodInvocation *call, const char *kind, const char *message)
{
    g_warning("portal: method=%s rejected error=%s message=%s",
        g_dbus_method_invocation_get_method_name(call), kind, message);
    char *name = g_strconcat(ERROR_PREFIX, kind, NULL);
    g_dbus_method_invocation_return_dbus_error(call, name, message);
    g_free(name);
}

static gboolean credentials(Service *service, const char *sender, guint *uid, guint *pid)
{
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_sync(service->bus, "org.freedesktop.DBus",
        "/org/freedesktop/DBus", "org.freedesktop.DBus", "GetConnectionUnixUser",
        g_variant_new("(s)", sender), G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE,
        3000, NULL, &error);
    if (!reply) { g_clear_error(&error); return FALSE; }
    g_variant_get(reply, "(u)", uid);
    g_variant_unref(reply);
    reply = g_dbus_connection_call_sync(service->bus, "org.freedesktop.DBus",
        "/org/freedesktop/DBus", "org.freedesktop.DBus", "GetConnectionUnixProcessID",
        g_variant_new("(s)", sender), G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE,
        3000, NULL, &error);
    if (!reply) { g_clear_error(&error); return FALSE; }
    g_variant_get(reply, "(u)", pid);
    g_variant_unref(reply);
    return TRUE;
}

static char *executable_for_pid(guint pid)
{
    char *link = g_strdup_printf("/proc/%u/exe", pid);
    char *executable = g_file_read_link(link, NULL);
    g_free(link);
    return executable;
}

static gboolean safe_component(const char *name);

static gboolean is_backend(Service *service, const char *sender)
{
    return service->backend_sender && g_str_equal(sender, service->backend_sender);
}

static gboolean safe_component(const char *name)
{
    if (!name || !*name || strlen(name) > 255 || g_str_equal(name, ".")
        || g_str_equal(name, "..")) return FALSE;
    for (const char *p = name; *p; ++p)
        if (*p == '/' || *p == '\\' || (guchar) *p < 32) return FALSE;
    return TRUE;
}

static gboolean within(const char *root, const char *path)
{
    return g_str_equal(root, path) ||
        (g_str_has_prefix(path, root) && path[strlen(root)] == '/');
}

static char *canonical_user_root(Service *service, guint uid)
{
    struct passwd *user = getpwuid(uid);
    if (!user || !safe_component(user->pw_name)) return NULL;
    char *data = g_build_filename(service->root_prefix, "Data", NULL);
    char *users = g_build_filename(data, "Users", NULL);
    char *requested = g_build_filename(users, user->pw_name, NULL);
    struct stat info;
    gboolean safe = !lstat(data, &info) && S_ISDIR(info.st_mode)
        && (service->test_mode || (!info.st_uid && !(info.st_mode & 0022)))
        && !lstat(users, &info) && S_ISDIR(info.st_mode)
        && (service->test_mode || (!info.st_uid && !(info.st_mode & 0022)))
        && !lstat(requested, &info) && S_ISDIR(info.st_mode)
        && (service->test_mode || (info.st_uid == uid && !(info.st_mode & 0022)));
    char *result = safe ? realpath(requested, NULL) : NULL;
    g_free(data); g_free(users); g_free(requested);
    return result;
}

static Request *find_request(Service *service, const char *id)
{
    for (GList *node = service->requests->head; node; node = node->next) {
        Request *request = node->data;
        if (g_str_equal(request->id, id)) return request;
    }
    return NULL;
}

static void announce(Service *service, Request *request)
{
    g_dbus_connection_emit_signal(service->bus, request->sender, PATH, IFACE,
        "Response", g_variant_new("(ou)", request->id, request->status), NULL);
}

static void end_request(Service *service, Request *request, guint status, const char *error)
{
    if (request->status != PENDING) return;
    request->status = status;
    request->error = g_strdup(error ? error : "");
    announce(service, request);
}

static void release_lease(Service *, const char *, const char *, const char *);
static void discard_request(Service *service, Request *request)
{
    release_lease(service, request->permission_owner, request->lease, request->sender);
    g_queue_remove(service->requests, request);
    request_free(request);
}

typedef struct { uid_t uid; gid_t gid; } FilesystemCredentials;

static void restore_filesystem_credentials(FilesystemCredentials previous)
{
    setfsuid(previous.uid); setfsgid(previous.gid);
    if ((uid_t)setfsuid((uid_t)-1) != previous.uid || (gid_t)setfsgid((gid_t)-1) != previous.gid)
        g_error("portal: could not restore filesystem credentials");
}

static gboolean use_user_filesystem(guint uid, int root_fd, FilesystemCredentials *previous)
{
    struct stat info;
    struct passwd *user = getpwuid(uid);
    if (!user || fstat(root_fd, &info) || info.st_uid != uid) { errno = EACCES; return FALSE; }
    previous->gid = setfsgid(user->pw_gid);
    previous->uid = setfsuid(uid);
    if ((uid_t)setfsuid((uid_t)-1) != uid || (gid_t)setfsgid((gid_t)-1) != user->pw_gid) {
        restore_filesystem_credentials(*previous); errno = EACCES; return FALSE;
    }
    return TRUE;
}

static int open_beneath(Request *request, const char *path, int flags, mode_t mode)
{
    if (!within(request->root, path)) { errno = EACCES; return -1; }
    int root_fd = open(request->root, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (root_fd < 0) return -1;
    const char *relative = g_str_equal(path, request->root)
        ? "." : path + strlen(request->root) + 1;
    struct open_how how = {
        .flags = (guint64) (flags | O_CLOEXEC),
        .mode = mode,
        .resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS,
    };
    FilesystemCredentials previous;
    if ((flags & O_CREAT) && !use_user_filesystem(request->user_uid, root_fd, &previous)) {
        close(root_fd); return -1;
    }
    int fd = syscall(SYS_openat2, root_fd, relative, &how, sizeof(how));
    int saved_errno = errno;
    if (flags & O_CREAT) restore_filesystem_credentials(previous);
    close(root_fd);
    errno = saved_errno;
    return fd;
}

/* Without a file type database, sound files would go unnoticed. The chooser in Ocean has the same check. */
static const char *audio_type(const char *header, gsize length, const char *path)
{
    if (length >= 10 && !memcmp(header, "ID3", 3)) return "audio/mpeg";
    if (length >= 4 && (guchar) header[0] == 0xff && ((guchar) header[1] & 0xe6) == 0xe2
        && ((guchar) header[2] & 0xf0) != 0xf0 && ((guchar) header[2] & 0x0c) != 0x0c) return "audio/mpeg";
    if (length >= 36 && !memcmp(header, "OggS", 4)
        && (!memcmp(header + 28, "\x01vorbis", 7) || !memcmp(header + 28, "OpusHead", 8))) return "audio/ogg";
    if (length >= 12 && !memcmp(header + 4, "ftyp", 4)) {
        /* Many M4A files only say that they are MP4, which could also be a video. */
        const char *dot = strrchr(path, '.');
        if (!memcmp(header + 8, "M4A ", 4) || !memcmp(header + 8, "M4B ", 4)
            || (dot && !g_ascii_strcasecmp(dot, ".m4a"))) return "audio/mp4";
    }
    return NULL;
}

/* The same goes for contacts: without the database a card is only a text. */
static const char *card_type(const char *header, gsize length)
{
    if (length >= 3 && !memcmp(header, "\xef\xbb\xbf", 3)) { header += 3; length -= 3; }
    while (length && g_ascii_isspace(*header)) { ++header; --length; }
    return length >= 11 && !g_ascii_strncasecmp(header, "BEGIN:VCARD", 11) ? "text/vcard" : NULL;
}

static gboolean allowed_type(Request *request, const char *path)
{
    if (!request->mime_types || !request->mime_types[0]) return TRUE;
    char header[4096];
    gsize length = 0;
    int fd = open_beneath(request, path, O_RDONLY | O_NONBLOCK, 0);
    if (fd < 0) return FALSE;
    ssize_t read_size = read(fd, header, sizeof(header));
    if (read_size > 0) length = (gsize) read_size;
    close(fd);
    if (!length) return FALSE;
    const char *known = NULL;
    if (length >= 8 && memcmp(header, "\x89PNG\r\n\x1a\n", 8) == 0)
        known = "image/png";
    else if (length >= 3 && (guchar) header[0] == 0xff
        && (guchar) header[1] == 0xd8 && (guchar) header[2] == 0xff)
        known = "image/jpeg";
    else if (length >= 12 && memcmp(header, "RIFF", 4) == 0
        && memcmp(header + 8, "WEBP", 4) == 0)
        known = "image/webp";
    else if (length >= 4 && memcmp(header, "\xed\xab\xee\xdb", 4) == 0)
        known = "application/x-rpm";
    else if (!(known = audio_type(header, length, path)))
        known = card_type(header, length);
    gboolean uncertain = FALSE;
    char *content_type = known ? NULL : g_content_type_guess(path,
        (const guchar *) header, length, &uncertain);
    char *guessed = content_type ? g_content_type_get_mime_type(content_type) : NULL;
    const char *mime = known ? known : guessed;
    /* The guess may only go by the file's name, so these have to pass audio_type() or card_type(). */
    if (!known && mime && (g_str_equal(mime, "audio/mpeg") || g_str_equal(mime, "audio/ogg")
            || g_str_equal(mime, "audio/mp4") || g_str_equal(mime, "text/vcard"))) mime = NULL;
    gboolean accepted = FALSE;
    for (char **allowed = request->mime_types; mime && *allowed; ++allowed) {
        const char *star = strchr(*allowed, '*');
        if (g_str_equal(*allowed, mime) || (star && !star[1]
            && !strncmp(*allowed, mime, star - *allowed))) { accepted = TRUE; break; }
    }
    g_free(content_type); g_free(guessed);
    return accepted;
}

static char *available_name(const char *directory, const char *name)
{
    struct stat info;
    char *path = g_build_filename(directory, name, NULL);
    if (lstat(path, &info) != 0 && errno == ENOENT) return path;
    g_free(path);
    const char *dot = strrchr(name, '.');
    gboolean extension = dot && dot != name && dot[1];
    char *stem = extension ? g_strndup(name, dot - name) : g_strdup(name);
    char *result = NULL;
    for (guint copy = 2; copy < 1000 && !result; ++copy) {
        char *candidate = g_strdup_printf("%s (%u)%s", stem, copy, extension ? dot : "");
        if (strlen(candidate) > NAME_MAX) { g_free(candidate); break; }
        path = g_build_filename(directory, candidate, NULL);
        g_free(candidate);
        if (lstat(path, &info) != 0 && errno == ENOENT) result = path;
        else g_free(path);
    }
    g_free(stem);
    return result;
}

static char *validated_path(Request *request, const char *path, gboolean save)
{
    if (!path || path[0] != '/' || strlen(path) > 4096) return NULL;
    char *canonical = save ? NULL : realpath(path, NULL);
    if (save) {
        char *parent = g_path_get_dirname(path);
        char *name = g_path_get_basename(path);
        char *directory = realpath(parent, NULL);
        if (directory && safe_component(name) && within(request->root, directory))
            canonical = available_name(directory, name);
        g_free(parent); g_free(name); g_free(directory);
    }
    if (!canonical || !within(request->root, canonical)) {
        g_free(canonical); return NULL;
    }
    if (!save) {
        struct stat info;
        if (lstat(canonical, &info) != 0
            || (g_str_equal(request->mode, "SelectDirectory")
                ? !S_ISDIR(info.st_mode) : !S_ISREG(info.st_mode))
            || (!g_str_equal(request->mode, "SelectDirectory")
                && !allowed_type(request, canonical))) {
            g_free(canonical); return NULL;
        }
    }
    return canonical;
}

#define GALLERY_PHOTOS 4000
#define GALLERY_VISITED 16000
#define GALLERY_DEPTH 6
#define GALLERY_STATE_BYTES (1024 * 1024)
#define GALLERY_DATA ".DataLocation/Applications/com.openwave.photos/Data/Gallery"

typedef struct {
    char *path, *name, *album, *mime;
    gint64 date;
    dev_t device;
    ino_t inode;
} GalleryEntry;

static void gallery_entry_free(gpointer value)
{
    GalleryEntry *entry = value;
    g_free(entry->path); g_free(entry->name); g_free(entry->album); g_free(entry->mime); g_free(entry);
}

static gboolean lease_valid(Service *service, Request *request)
{
    if (service->test_mode) return TRUE;
    char *owner = openwave_service_owner(service->bus, "org.openwave.Permissions", "/run/openwave/permissiond.pid", NULL);
    GVariant *reply = owner && request->lease && !g_strcmp0(owner, request->permission_owner)
        ? g_dbus_connection_call_sync(service->bus, owner, "/org/openwave/Permissions", "org.openwave.Permissions1", "CheckLease",
            g_variant_new("(ss)", request->lease, request->sender), G_VARIANT_TYPE("(b)"), 0, 1500, NULL, NULL) : NULL;
    gboolean valid = FALSE;
    if (reply) { g_variant_get(reply, "(b)", &valid); g_variant_unref(reply); }
    g_free(owner); return valid;
}

static const char *gallery_mime(int fd)
{
    unsigned char h[16]; ssize_t size = pread(fd, h, sizeof(h), 0);
    if (size >= 8 && !memcmp(h, "\x89PNG\r\n\x1a\n", 8)) return "image/png";
    if (size >= 3 && h[0] == 0xff && h[1] == 0xd8 && h[2] == 0xff) return "image/jpeg";
    if (size >= 12 && !memcmp(h, "RIFF", 4) && !memcmp(h + 8, "WEBP", 4)) return "image/webp";
    if (size >= 6 && (!memcmp(h, "GIF87a", 6) || !memcmp(h, "GIF89a", 6))) return "image/gif";
    if (size >= 2 && !memcmp(h, "BM", 2)) return "image/bmp";
    return NULL;
}

static guint32 tiff_number(const guchar *data, gsize size, gsize at, guint width, gboolean little)
{
    if (at > size || width > size - at) return 0;
    guint32 value = 0;
    for (guint i = 0; i < width; ++i)
        value |= (guint32) data[at + i] << (8 * (little ? i : width - 1 - i));
    return value;
}

static gsize tiff_entry(const guchar *data, gsize size, gsize directory, guint16 tag, gboolean little)
{
    if (!directory || directory >= size) return 0;
    guint32 count = tiff_number(data, size, directory, 2, little);
    for (guint32 i = 0; i < count && i < 512; ++i) {
        gsize at = directory + 2 + (gsize) i * 12;
        if (at > size || size - at < 12) return 0;
        if (tiff_number(data, size, at, 2, little) == tag) return at;
    }
    return 0;
}

static gint64 tiff_date(const guchar *data, gsize size)
{
    if (size < 8) return 0;
    gboolean little = data[0] == 'I';
    gsize pointer = tiff_entry(data, size, tiff_number(data, size, 4, 4, little), 0x8769, little);
    if (!pointer) return 0;
    gsize taken = tiff_entry(data, size, tiff_number(data, size, pointer + 8, 4, little), 0x9003, little);
    if (!taken || tiff_number(data, size, taken + 4, 4, little) < 19) return 0;
    gsize offset = tiff_number(data, size, taken + 8, 4, little);
    if (offset > size || size - offset < 19) return 0;
    char text[20] = { 0 };
    memcpy(text, data + offset, 19);
    int year, month, day, hour, minute, second;
    if (sscanf(text, "%4d:%2d:%2d %2d:%2d:%2d", &year, &month, &day, &hour, &minute, &second) != 6) return 0;
    GDateTime *when = g_date_time_new_local(year, month, day, hour, minute, second);
    if (!when) return 0;
    gint64 result = g_date_time_to_unix(when);
    g_date_time_unref(when);
    return result;
}

static gint64 exif_date(const guchar *head, gsize length)
{
    if (length < 4 || head[0] != 0xff || head[1] != 0xd8) return 0;
    gsize offset = 2;
    while (offset + 4 <= length && head[offset] == 0xff) {
        guchar marker = head[offset + 1];
        gsize segment = (gsize) head[offset + 2] << 8 | head[offset + 3];
        if (marker == 0xda || segment < 2) break;
        if (marker == 0xe1 && segment >= 8 && length - offset >= 10 && !memcmp(head + offset + 4, "Exif\0\0", 6))
            return tiff_date(head + offset + 10, MIN(segment - 8, length - offset - 10));
        offset += 2 + segment;
    }
    return 0;
}

static gint64 photo_date(int fd, const struct stat *info)
{
    enum { HEAD = 128 * 1024 };
    guchar *head = g_malloc(HEAD);
    ssize_t length = pread(fd, head, HEAD, 0);
    gint64 taken = length > 0 ? exif_date(head, (gsize) length) : 0;
    g_free(head);
    return taken ? taken : (gint64) info->st_mtime;
}

static void scan_gallery(Request *request, const char *path, const char *album, gboolean by_folder,
    guint depth, guint *visited)
{
    if (depth > GALLERY_DEPTH || *visited >= GALLERY_VISITED
        || g_hash_table_size(request->gallery) >= GALLERY_PHOTOS) return;
    int fd = open_beneath(request, path, O_RDONLY | O_DIRECTORY, 0);
    if (fd < 0) return;
    DIR *dir = fdopendir(fd);
    if (!dir) { close(fd); return; }
    struct dirent *item;
    while (*visited < GALLERY_VISITED && g_hash_table_size(request->gallery) < GALLERY_PHOTOS && (item = readdir(dir))) {
        if (item->d_name[0] == '.' || !safe_component(item->d_name)
            || !g_utf8_validate(item->d_name, -1, NULL)) continue;
        ++*visited;
        struct stat st;
        if (fstatat(dirfd(dir), item->d_name, &st, AT_SYMLINK_NOFOLLOW)) continue;
        char *child = g_build_filename(path, item->d_name, NULL);
        if (S_ISDIR(st.st_mode)) {
            if (strcmp(item->d_name, "Android"))
                scan_gallery(request, child, by_folder ? item->d_name : album, by_folder, depth + 1, visited);
        } else if (S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= 64 * 1024 * 1024) {
            int image = open_beneath(request, child, O_RDONLY | O_NONBLOCK, 0);
            struct stat opened;
            const char *mime = image >= 0 ? gallery_mime(image) : NULL;
            if (mime && !fstat(image, &opened) && opened.st_dev == st.st_dev && opened.st_ino == st.st_ino
                && allowed_type(request, child)) {
                GalleryEntry *entry = g_new0(GalleryEntry, 1);
                entry->path = g_strdup(child); entry->name = g_strdup(item->d_name);
                entry->album = g_strdup(album); entry->mime = g_strdup(mime);
                entry->date = photo_date(image, &opened);
                entry->device = st.st_dev; entry->inode = st.st_ino;
                g_hash_table_insert(request->gallery, g_uuid_string_random(), entry);
            }
            if (image >= 0) close(image);
        }
        g_free(child);
    }
    closedir(dir);
}

static void load_gallery(Request *request)
{
    static const struct { const char *folder, *album; } sources[] = {
        { "Pictures", "Pictures" }, { "Downloads", "Downloads" }, { "Documents", "Documents" },
        { "AndroidData/DCIM", "Camera" }, { "AndroidData/Pictures", "Android pictures" },
        { "AndroidData/Download", "Android downloads" }, { GALLERY_DATA "/Images", "Selected photos" },
    };
    if (request->gallery_loaded) return;
    request->gallery_loaded = TRUE;
    request->gallery = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, gallery_entry_free);
    guint visited = 0;
    for (guint i = 0; i < G_N_ELEMENTS(sources); ++i) {
        char *path = g_build_filename(request->root, sources[i].folder, NULL);
        scan_gallery(request, path, sources[i].album,
            !g_str_equal(sources[i].folder, GALLERY_DATA "/Images"), 0, &visited);
        g_free(path);
    }
}

static char *gallery_state(Request *request)
{
    char *path = g_build_filename(request->root, GALLERY_DATA, "library.json", NULL);
    int fd = open_beneath(request, path, O_RDONLY | O_NONBLOCK, 0);
    g_free(path);
    struct stat info;
    char *state = NULL;
    if (fd >= 0 && !fstat(fd, &info) && S_ISREG(info.st_mode)
        && info.st_size > 0 && info.st_size <= GALLERY_STATE_BYTES) {
        state = g_malloc0((gsize) info.st_size + 1);
        ssize_t length = pread(fd, state, (size_t) info.st_size, 0);
        if (length != info.st_size || !g_utf8_validate(state, length, NULL)) g_clear_pointer(&state, g_free);
    }
    if (fd >= 0) close(fd);
    return state ? state : g_strdup("");
}

static int open_gallery_entry(Request *request, GalleryEntry *entry)
{
    if (!entry) { errno = EACCES; return -1; }
    int fd = open_beneath(request, entry->path, O_RDONLY | O_NONBLOCK, 0);
    struct stat st;
    if (fd >= 0 && (!fstat(fd, &st) && S_ISREG(st.st_mode)
        && st.st_dev == entry->device && st.st_ino == entry->inode
        && st.st_size > 0 && st.st_size <= 64 * 1024 * 1024 && gallery_mime(fd))) return fd;
    if (fd >= 0) close(fd);
    return -1;
}

static void gallery_method(Service *service, Request *request, const char *sender,
    const char *method, GVariant *parameters, GDBusMethodInvocation *call)
{
    if (!is_backend(service, sender)) { fail(call, "Unauthorized", "Only the registered backend may access gallery previews."); return; }
    if (!request->image_sources || request->status != PENDING || !lease_valid(service, request)) {
        fail(call, "PermissionDenied", "A pending image request with a live file grant is required."); return;
    }
    load_gallery(request);
    if (!strcmp(method, "ListGallery")) {
        GVariantBuilder items; g_variant_builder_init(&items, G_VARIANT_TYPE("a(sssssx)"));
        GHashTableIter iter; gpointer token, value;
        g_hash_table_iter_init(&iter, request->gallery);
        while (g_hash_table_iter_next(&iter, &token, &value)) {
            GalleryEntry *entry = value;
            g_variant_builder_add(&items, "(sssssx)", (char *)token, entry->name, entry->album, entry->mime,
                entry->path, entry->date);
        }
        char *state = gallery_state(request);
        g_dbus_method_invocation_return_value(call,
            g_variant_new("(@a(sssssx)s)", g_variant_builder_end(&items), state));
        g_free(state); return;
    }
    if (!strcmp(method, "OpenGalleryItem")) {
        const char *id, *token; g_variant_get(parameters, "(&o&s)", &id, &token);
        int fd = open_gallery_entry(request, g_hash_table_lookup(request->gallery, token));
        GUnixFDList *fds = g_unix_fd_list_new();
        int handle = fd < 0 ? -1 : g_unix_fd_list_append(fds, fd, NULL);
        if (fd >= 0) close(fd);
        if (handle < 0) fail(call, "InvalidSelection", "The gallery item is unavailable or changed.");
        else g_dbus_method_invocation_return_value_with_unix_fd_list(call, g_variant_new("(h)", handle), fds);
        g_object_unref(fds); return;
    }
    const char *id; guint status; char **tokens;
    g_variant_get(parameters, "(&ou^as)", &id, &status, &tokens);
    guint count = g_strv_length(tokens);
    if ((status != SELECTED && status != CANCELLED) || (status == SELECTED && !count)
        || count > (!strcmp(request->mode, "OpenFiles") ? 32u : 1u)) {
        fail(call, "InvalidRequest", "Invalid gallery selection count or status."); g_strfreev(tokens); return;
    }
    g_ptr_array_set_size(request->paths, 0);
    for (guint i = 0; status == SELECTED && i < count; ++i) {
        GalleryEntry *entry = g_hash_table_lookup(request->gallery, tokens[i]);
        int fd = open_gallery_entry(request, entry);
        if (fd < 0) {
            g_ptr_array_set_size(request->paths, 0); g_strfreev(tokens);
            fail(call, "InvalidSelection", "The gallery item is unavailable or changed."); return;
        }
        close(fd); g_ptr_array_add(request->paths, g_strdup(entry->path));
    }
    g_strfreev(tokens); end_request(service, request, status, NULL);
    g_dbus_method_invocation_return_value(call, NULL);
}

#define ANDROID_FOLDER "AndroidData"
#define FOLDER_ENTRIES 4000

static gboolean inside_android_folder(Request *request, const char *path)
{
    char *android = g_build_filename(request->root, ANDROID_FOLDER, NULL);
    gboolean inside = strlen(path) <= 4096 && within(android, path);
    if (inside && path[strlen(android)]) {
        char **parts = g_strsplit(path + strlen(android) + 1, "/", -1);
        for (char **part = parts; inside && *part; ++part) inside = safe_component(*part);
        inside = inside && parts[0];
        g_strfreev(parts);
    }
    g_free(android);
    return inside;
}

static void list_folder(Service *service, Request *request, const char *sender,
    GVariant *parameters, GDBusMethodInvocation *call)
{
    if (!is_backend(service, sender)) { fail(call, "Unauthorized", "Only the registered backend may list folders."); return; }
    if (request->status != PENDING || (strcmp(request->mode, "OpenFile") && strcmp(request->mode, "OpenFiles"))
        || !lease_valid(service, request)) {
        fail(call, "PermissionDenied", "A pending open request with a live file grant is required."); return;
    }
    const char *id, *path;
    g_variant_get(parameters, "(&o&s)", &id, &path);
    int fd = inside_android_folder(request, path) ? open_beneath(request, path, O_RDONLY | O_DIRECTORY, 0) : -1;
    DIR *dir = fd < 0 ? NULL : fdopendir(fd);
    if (!dir) {
        if (fd >= 0) close(fd);
        fail(call, "InvalidSelection", "The folder is unavailable."); return;
    }
    GVariantBuilder entries; g_variant_builder_init(&entries, G_VARIANT_TYPE("a(sbbxx)"));
    struct dirent *item;
    guint count = 0;
    while (count < FOLDER_ENTRIES && (item = readdir(dir))) {
        if (!safe_component(item->d_name) || !g_utf8_validate(item->d_name, -1, NULL)) continue;
        struct stat st;
        if (fstatat(dirfd(dir), item->d_name, &st, AT_SYMLINK_NOFOLLOW)
            || (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode))) continue;
        gboolean folder = S_ISDIR(st.st_mode), accepted = FALSE;
        if (!folder) {
            char *child = g_build_filename(path, item->d_name, NULL);
            accepted = allowed_type(request, child);
            g_free(child);
        }
        g_variant_builder_add(&entries, "(sbbxx)", item->d_name, folder, accepted,
            folder ? (gint64) 0 : (gint64) st.st_size, (gint64) st.st_mtime);
        ++count;
    }
    closedir(dir);
    g_dbus_method_invocation_return_value(call, g_variant_new("(@a(sbbxx))", g_variant_builder_end(&entries)));
}

static gboolean valid_mimes(char **mimes)
{
    if (!mimes) return TRUE;
    if (g_strv_length(mimes) > 32) return FALSE;
    for (char **item = mimes; *item; ++item) {
        if (strlen(*item) > 128 || !strchr(*item, '/')) return FALSE;
        const char *slash = strchr(*item, '/');
        if (slash == *item || !slash[1] || strchr(slash + 1, '/')) return FALSE;
        for (const char *p = *item; *p; ++p)
            if (!(g_ascii_isalnum(*p) || strchr("/-.+", *p)
                || (*p == '*' && p == slash + 1 && !p[1]))) return FALSE;
    }
    return TRUE;
}

static gboolean valid_options(GVariant *options)
{
    GVariantIter iterator;
    const char *key;
    GVariant *value;
    g_variant_iter_init(&iterator, options);
    while (g_variant_iter_next(&iterator, "{&sv}", &key, &value)) {
        gboolean valid = TRUE;
        if (g_str_equal(key, "title") || g_str_equal(key, "muted_title")
            || g_str_equal(key, "primary_title") || g_str_equal(key, "initial_directory")
            || g_str_equal(key, "suggested_filename") || g_str_equal(key, "parent_window")
            || g_str_equal(key, "request_identifier") || g_str_equal(key, "directory_token")
            || g_str_equal(key, "image_source"))
            valid = g_variant_is_of_type(value, G_VARIANT_TYPE_STRING);
        else if (g_str_equal(key, "mime_types"))
            valid = g_variant_is_of_type(value, G_VARIANT_TYPE("as"));
        else if (g_str_equal(key, "multiple") || g_str_equal(key, "image_sources"))
            valid = g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN);
        g_variant_unref(value);
        if (!valid) return FALSE;
    }
    return TRUE;
}

static GKeyFile *directory_store(void)
{
    const char *path = DIRECTORY_STORE;
    struct stat st; GKeyFile *file = g_key_file_new();
    if (!lstat(path, &st)) {
        if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0077) || st.st_nlink != 1 || st.st_size > 1048576
            || !g_key_file_load_from_file(file, path, 0, NULL)) { g_key_file_unref(file); return NULL; }
    } else if (errno != ENOENT) { g_key_file_unref(file); return NULL; }
    gsize count; char **groups = g_key_file_get_groups(file, &count);
    gboolean changed = FALSE;
    for (gsize i = 0; i < count; ++i) {
        char *app = g_key_file_get_string(file, groups[i], "Application", NULL);
        const char *id = !g_strcmp0(app, "browser") ? "com.openwave.ocean"
            : !g_strcmp0(app, "settings") ? "com.openwave.settings"
            : !g_strcmp0(app, "files") ? "com.openwave.files" : NULL;
        if (id) { g_key_file_set_string(file, groups[i], "Application", id); changed = TRUE; }
        g_free(app);
    }
    g_strfreev(groups);
    if (changed) {
        gsize length; char *contents = g_key_file_to_data(file, &length, NULL);
        gboolean okay = g_file_set_contents_full(path, contents, length,
            G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE, 0600, NULL);
        g_free(contents);
        if (!okay) { g_key_file_unref(file); return NULL; }
    }
    return file;
}
static char *remember_directory(Service *service, Request *request)
{
    GKeyFile *file = directory_store();
    if (!file) return NULL;
    gsize count = 0; char **groups = g_key_file_get_groups(file, &count);
    if (request->paths->len != 1) { g_strfreev(groups); g_key_file_unref(file); return NULL; }
    const char *path = g_ptr_array_index(request->paths, 0); struct stat st;
    int fd = open_beneath(request, path, O_RDONLY | O_DIRECTORY, 0);
    gboolean okay = fd >= 0 && !fstat(fd, &st); if (fd >= 0) close(fd);
    if (!okay) { g_strfreev(groups); g_key_file_unref(file); return NULL; }
    guint owned = 0;
    for (gsize i = 0; i < count; ++i) {
        char *app = g_key_file_get_string(file, groups[i], "Application", NULL);
        char *root = g_key_file_get_string(file, groups[i], "Root", NULL);
        char *saved = g_key_file_get_string(file, groups[i], "Path", NULL);
        gboolean mine = !g_strcmp0(app, request->application) && !g_strcmp0(root, request->root);
        owned += mine;
        gboolean same = mine && !g_strcmp0(saved, path)
            && st.st_dev == g_key_file_get_uint64(file, groups[i], "Device", NULL)
            && st.st_ino == g_key_file_get_uint64(file, groups[i], "Inode", NULL);
        g_free(app); g_free(root); g_free(saved);
        if (same) {
            char *token = g_strdup(groups[i]); g_strfreev(groups); g_key_file_unref(file); return token;
        }
    }
    g_strfreev(groups);
    if (count >= 1024 || owned >= 64) { g_key_file_unref(file); return NULL; }
    char *token = g_uuid_string_random();
    g_key_file_set_string(file, token, "Application", request->application);
    g_key_file_set_string(file, token, "Root", request->root);
    g_key_file_set_string(file, token, "Path", path);
    g_key_file_set_uint64(file, token, "Device", st.st_dev); g_key_file_set_uint64(file, token, "Inode", st.st_ino);
    gsize serialized = 0; char *contents = g_key_file_to_data(file, &serialized, NULL); g_free(contents);
    okay = serialized <= 1048576 && g_key_file_save_to_file(file, DIRECTORY_STORE, NULL)
        && !chmod(DIRECTORY_STORE, 0600);
    g_key_file_unref(file); (void)service;
    if (!okay) g_clear_pointer(&token, g_free);
    return token;
}
static char *download_directory(Service *service, const char *token, const char *app, const char *root, guint uid)
{
    if (!token || !*token) {
        int root_fd = open(root, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (root_fd < 0) return NULL;
        FilesystemCredentials previous;
        if (!use_user_filesystem(uid, root_fd, &previous)) { close(root_fd); return NULL; }
        gboolean okay = !mkdirat(root_fd, "Downloads", 0700) || errno == EEXIST;
        struct open_how how = {.flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC,
            .resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS};
        int fd = okay ? syscall(SYS_openat2, root_fd, "Downloads", &how, sizeof(how)) : -1;
        struct stat info;
        okay = fd >= 0 && !fstat(fd, &info) && info.st_uid == uid;
        if (fd >= 0) close(fd);
        restore_filesystem_credentials(previous); close(root_fd);
        return okay ? g_build_filename(root, "Downloads", NULL) : NULL;
    }
    GKeyFile *file = directory_store(); if (!file) return NULL;
    char *owner = g_key_file_get_string(file, token, "Application", NULL);
    char *user = g_key_file_get_string(file, token, "Root", NULL);
    char *path = g_key_file_get_string(file, token, "Path", NULL);
    Request request = {.root = (char *)root}; struct stat st;
    int fd = path && !g_strcmp0(app, owner) && !g_strcmp0(root, user) ? open_beneath(&request, path, O_RDONLY | O_DIRECTORY, 0) : -1;
    gboolean okay = fd >= 0 && !fstat(fd, &st) && st.st_dev == g_key_file_get_uint64(file, token, "Device", NULL)
        && st.st_ino == g_key_file_get_uint64(file, token, "Inode", NULL);
    if (fd >= 0) close(fd);
    g_key_file_unref(file); g_free(owner); g_free(user); (void)service;
    if (!okay) g_clear_pointer(&path, g_free);
    return path;
}
typedef struct { Service *service; char *id; char *owner; char *sender; } Authorization;
static void release_lease(Service *service, const char *owner, const char *lease, const char *sender)
{
    if (!owner || !lease || !*lease) return;
    g_dbus_connection_call(service->bus, owner, "/org/openwave/Permissions", "org.openwave.Permissions1", "ReleaseLease",
        g_variant_new("(ss)", lease, sender), NULL, 0, 1000, NULL, NULL, NULL);
}
static void authorized(GObject *source, GAsyncResult *result, gpointer data)
{
    Authorization *auth = data; Service *service = auth->service;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    Request *request = find_request(service, auth->id);
    if (request) request->authorizing = FALSE;
    if (reply) {
        const char *lease; g_variant_get(reply, "(&s)", &lease);
        if (request && request->status == PENDING) {
            request->lease = g_strdup(lease); request->permission_owner = g_strdup(auth->owner);
            g_message("portal: authorized request=%s appId=%s mode=%s", request->id, request->application, request->mode);
            if (!strcmp(request->mode, "CreateFile")) {
                char *path = g_build_filename(request->initial, request->suggested, NULL);
                g_ptr_array_add(request->paths, path); end_request(service, request, SELECTED, NULL);
            }
        } else release_lease(service, auth->owner, lease, auth->sender);
        g_variant_unref(reply);
    } else if (request && request->status == PENDING) {
        g_warning("portal: authorization failed request=%s reason=%s", request->id, error ? error->message : "No reply");
        end_request(service, request, FAILED, "File access was not authorized.");
    }
    g_clear_error(&error); g_free(auth->id); g_free(auth->owner); g_free(auth->sender); g_free(auth);
}
static void authorize(Service *service, Request *request)
{
    if (service->test_mode) return;
    char *owner = openwave_service_owner(service->bus, "org.openwave.Permissions", "/run/openwave/permissiond.pid", NULL);
    if (!owner) { end_request(service, request, FAILED, "The permission service is unavailable."); return; }
    const char *permission = (!strcmp(request->mode, "SaveFile") || !strcmp(request->mode, "CreateFile")) ? "files.write"
        : !strcmp(request->mode, "SelectDirectory") ? "files.directory" : "files.read";
    Authorization *auth = g_new0(Authorization, 1);
    auth->service = service; auth->id = g_strdup(request->id); auth->owner = owner; auth->sender = g_strdup(request->sender);
    request->authorizing = TRUE;
    g_dbus_connection_call(service->bus, owner, "/org/openwave/Permissions", "org.openwave.Permissions1", "AuthorizeFileChooser",
        g_variant_new("(ss)", request->sender, permission), G_VARIANT_TYPE("(s)"), 0, 130000, NULL, authorized, auth);
}
static void open_request(Service *service, const char *sender, const char *mode,
                         GVariant *parameters, GDBusMethodInvocation *call)
{
    if (!service->backend_sender && strcmp(mode, "CreateFile")) {
        fail(call, "BackendUnavailable", "The file chooser is unavailable."); return;
    }
    if (g_queue_get_length(service->requests) >= 64) {
        fail(call, "Busy", "Too many file chooser requests."); return;
    }
    guint uid = 0, pid = 0;
    if (!credentials(service, sender, &uid, &pid)) {
        fail(call, "Unauthorized", "Could not verify the requesting process."); return;
    }
    GVariant *identity = service->test_mode ? NULL : openwave_resolve_caller(service->bus, sender, NULL);
    guint user_uid = uid;
    if (!service->test_mode && (!identity || !g_variant_lookup(identity, "userId", "u", &user_uid))) {
        if (identity) g_variant_unref(identity);
        fail(call, "Unauthorized", "The requester is not a live managed application."); return;
    }
    const char *appid = NULL;
    if (identity) g_variant_lookup(identity, "appId", "&s", &appid);
    g_autofree char *verified_app = g_strdup(appid);
    if (identity) g_variant_unref(identity);
    char *root = canonical_user_root(service, user_uid);
    char *executable = service->test_mode ? executable_for_pid(pid) : NULL;
    if (!root || (service->test_mode && !executable)) {
        fail(call, "Unauthorized", "The requester has no verified user storage or executable.");
        g_free(root); g_free(executable); return;
    }
    GVariant *options = g_variant_get_child_value(parameters, 0);
    if (!valid_options(options)) {
        fail(call, "InvalidRequest", "File chooser option has an invalid type.");
        g_variant_unref(options); g_free(root); g_free(executable); return;
    }
    const char *title = NULL, *muted_title = NULL, *primary_title = NULL;
    const char *initial = NULL, *suggested = NULL, *parent = NULL;
    const char *identifier = NULL, *image_source = NULL;
    gboolean image_sources = FALSE;
    g_variant_lookup(options, "title", "&s", &title);
    g_variant_lookup(options, "muted_title", "&s", &muted_title);
    g_variant_lookup(options, "primary_title", "&s", &primary_title);
    g_variant_lookup(options, "initial_directory", "&s", &initial);
    g_variant_lookup(options, "suggested_filename", "&s", &suggested);
    g_variant_lookup(options, "parent_window", "&s", &parent);
    g_variant_lookup(options, "request_identifier", "&s", &identifier);
    g_variant_lookup(options, "image_source", "&s", &image_source);
    g_variant_lookup(options, "image_sources", "b", &image_sources);
    char **mimes = NULL;
    g_variant_lookup(options, "mime_types", "^as", &mimes);
    gboolean multiple = FALSE;
    g_variant_lookup(options, "multiple", "b", &multiple);
    gboolean valid = (!title || strlen(title) <= 128)
        && (!muted_title || strlen(muted_title) <= 128)
        && (!primary_title || strlen(primary_title) <= 128)
        && (!parent || strlen(parent) <= 128)
        && (!identifier || strlen(identifier) <= 128)
        && (!image_source || !strcmp(image_source, "files") || !strcmp(image_source, "gallery"))
        && (!suggested || safe_component(suggested)) && valid_mimes(mimes)
        && (!multiple || g_str_equal(mode, "OpenFile") || g_str_equal(mode, "OpenFiles"));
    const char *directory_token = NULL;
    g_variant_lookup(options, "directory_token", "&s", &directory_token);
    g_autofree char *downloads = g_build_filename(root, "Downloads", NULL);
    gboolean default_save = !strcmp(mode, "SaveFile") && initial && !strcmp(initial, downloads);
    char *initial_path = (!strcmp(mode, "CreateFile") || default_save)
        ? download_directory(service, default_save ? NULL : directory_token, verified_app, root, user_uid)
        : initial && *initial ? realpath(initial, NULL) : g_strdup(root);
    if (!strcmp(mode, "CreateFile") && (!suggested || !*suggested || (directory_token && strlen(directory_token) > 128))) valid = FALSE;
    if (!initial_path || !within(root, initial_path)
        || !g_file_test(initial_path, G_FILE_TEST_IS_DIR)) valid = FALSE;
    if (!valid) {
        fail(call, "InvalidRequest", "Invalid file chooser options or initial directory.");
        g_free(initial_path); g_strfreev(mimes); g_variant_unref(options);
        g_free(root); g_free(executable); return;
    }
    Request *request = g_new0(Request, 1);
    request->sender = g_strdup(sender);
    request->mode = g_strdup(multiple ? "OpenFiles" : mode);
    request->title = g_strdup(title && *title ? title : mode);
    request->muted_title = g_strdup(muted_title ? muted_title : "");
    request->primary_title = g_strdup(primary_title ? primary_title : "");
    request->root = root;
    request->initial = initial_path;
    request->suggested = g_strdup(suggested ? suggested : "");
    if (!strcmp(mode, "CreateFile")) {
        for (guint suffix = 1; suffix < 10000; ++suffix) {
            char *candidate = g_build_filename(initial_path, request->suggested, NULL);
            struct stat st; gboolean exists = !lstat(candidate, &st); g_free(candidate);
            if (!exists) break;
            g_free(request->suggested);
            const char *dot = strrchr(suggested, '.');
            if (dot == suggested) dot = NULL;
            char *stem = dot ? g_strndup(suggested, dot - suggested) : g_strdup(suggested);
            request->suggested = g_strdup_printf("%s (%u)%s", stem, suffix, dot ? dot : ""); g_free(stem);
        }
    }
    request->parent = g_strdup(parent ? parent : "");
    request->request_identifier = g_strdup(identifier ? identifier : "");
    request->application = service->test_mode ? g_path_get_basename(executable)
                                              : g_strdup(verified_app);
    request->mime_types = mimes;
    for (char **mime = mimes; mime && *mime; ++mime)
        if (g_str_has_prefix(*mime, "image/")) image_sources = TRUE;
    request->image_sources = image_sources && (!strcmp(mode, "OpenFile") || !strcmp(mode, "OpenFiles"));
    request->image_source = g_strdup(image_source ? image_source : "files");
    request->paths = g_ptr_array_new_with_free_func(g_free);
    request->uid = uid; request->user_uid = user_uid; request->pid = pid;
    char *uuid = g_uuid_string_random();
    for (char *p = uuid; *p; ++p) if (*p == '-') *p = '_';
    request->id = g_strdup_printf("/org/openwave/portal/request/r%s", uuid);
    g_free(uuid); g_free(executable); g_variant_unref(options);
    g_queue_push_tail(service->requests, request);
    g_dbus_method_invocation_return_value(call, g_variant_new("(o)", request->id));
    authorize(service, request);
}

static void return_result(Service *service, Request *request,
                          GDBusMethodInvocation *call)
{
    if (request->status == PENDING) {
        fail(call, "Pending", "The file chooser has not finished."); return;
    }
    GUnixFDList *fds = g_unix_fd_list_new();
    GVariantBuilder names, handles;
    g_variant_builder_init(&names, G_VARIANT_TYPE("as"));
    g_variant_builder_init(&handles, G_VARIANT_TYPE("ah"));
    if (request->status == SELECTED) {
        if (!service->test_mode) {
            char *owner = openwave_service_owner(service->bus, "org.openwave.Permissions", "/run/openwave/permissiond.pid", NULL);
            GVariant *reply = owner && request->lease && !g_strcmp0(owner, request->permission_owner)
                ? g_dbus_connection_call_sync(service->bus, owner, "/org/openwave/Permissions", "org.openwave.Permissions1", "ValidateLease",
                    g_variant_new("(ss)", request->lease, request->sender), G_VARIANT_TYPE("(b)"), 0, 1500, NULL, NULL) : NULL;
            gboolean valid = FALSE;
            if (reply) { g_variant_get(reply, "(b)", &valid); g_variant_unref(reply); }
            g_free(owner);
            if (!valid) {
                g_object_unref(fds); fail(call, "PermissionDenied", "The file grant expired or was revoked.");
                discard_request(service, request); return;
            }
        }
        for (guint i = 0; i < request->paths->len; ++i) {
            const char *saved_path = g_ptr_array_index(request->paths, i);
            gboolean save = g_str_equal(request->mode, "SaveFile") || g_str_equal(request->mode, "CreateFile");
            char *path = validated_path(request, saved_path, save);
            if (!path) {
                g_object_unref(fds);
                fail(call, "InvalidSelection", "The selected resource is no longer available.");
                discard_request(service, request); return;
            }
            int flags = save ? O_WRONLY | O_CREAT | O_EXCL
                : g_str_equal(request->mode, "SelectDirectory") ? O_RDONLY | O_DIRECTORY
                : O_RDONLY;
            int fd = open_beneath(request, path, flags, save ? 0600 : 0);
            int handle = fd < 0 ? -1 : g_unix_fd_list_append(fds, fd, NULL);
            if (fd >= 0) close(fd);
            if (handle < 0) {
                g_free(path); g_object_unref(fds);
                fail(call, "InvalidSelection", "Could not open the selected resource.");
                discard_request(service, request); return;
            }
            char *name = g_path_get_basename(path);
            g_variant_builder_add(&names, "s", name);
            g_variant_builder_add(&handles, "h", handle);
            g_free(name); g_free(path);
        }
    }
    g_dbus_method_invocation_return_value_with_unix_fd_list(call,
        g_variant_new("(u@as@ah)", request->status,
            g_variant_builder_end(&names), g_variant_builder_end(&handles)), fds);
    g_object_unref(fds);
    discard_request(service, request);
}

#define SCREENSHOT_BYTES (16 * 1024 * 1024)

static int open_screenshot_directory(int parent, const char *name)
{
    if (mkdirat(parent, name, 0700) && errno != EEXIST) return -1;
    struct open_how how = {
        .flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC,
        .resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS,
    };
    return syscall(SYS_openat2, parent, name, &how, sizeof(how));
}

static char *write_screenshot(const char *root, guint uid, const guchar *data, gsize length)
{
    int root_fd = open(root, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (root_fd < 0) return NULL;
    FilesystemCredentials previous;
    if (!use_user_filesystem(uid, root_fd, &previous)) { close(root_fd); return NULL; }
    char *result = NULL;
    int pictures = open_screenshot_directory(root_fd, "Pictures");
    int folder = pictures >= 0 ? open_screenshot_directory(pictures, "Screenshots") : -1;
    GDateTime *now = g_date_time_new_now_local();
    char *stamp = now ? g_date_time_format(now, "Screenshot %Y-%m-%d %H-%M-%S") : NULL;
    for (guint number = 1; folder >= 0 && stamp && !result && number <= 100; ++number) {
        char *name = number == 1 ? g_strdup_printf("%s.png", stamp)
            : g_strdup_printf("%s (%u).png", stamp, number);
        int fd = openat(folder, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) {
            gboolean taken = errno == EEXIST;
            g_free(name);
            if (taken) continue;
            break;
        }
        gsize written = 0;
        while (written < length) {
            ssize_t count = write(fd, data + written, length - written);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) break;
            written += (gsize) count;
        }
        gboolean saved = written == length && !fdatasync(fd);
        if (close(fd)) saved = FALSE;
        if (saved) result = g_build_filename(root, "Pictures", "Screenshots", name, NULL);
        g_free(name);
        if (!saved) break;
    }
    g_free(stamp);
    if (now) g_date_time_unref(now);
    if (folder >= 0) close(folder);
    if (pictures >= 0) close(pictures);
    restore_filesystem_credentials(previous);
    close(root_fd);
    return result;
}

static void save_screenshot(Service *service, const char *sender, GVariant *parameters,
                            GDBusMethodInvocation *call)
{
    if (!is_backend(service, sender)) {
        fail(call, "Unauthorized", "Only the registered backend may save screenshots."); return;
    }
    GVariant *bytes = g_variant_get_child_value(parameters, 0);
    gsize length = 0;
    const guchar *data = g_variant_get_fixed_array(bytes, &length, sizeof(guchar));
    if (length <= 8 || length > SCREENSHOT_BYTES || memcmp(data, "\x89PNG\r\n\x1a\n", 8)) {
        fail(call, "InvalidRequest", "A screenshot must be a PNG image of at most 16 MiB.");
        g_variant_unref(bytes); return;
    }
    guint uid = 0, pid = 0;
    char *root = credentials(service, sender, &uid, &pid) ? canonical_user_root(service, uid) : NULL;
    char *path = root ? write_screenshot(root, uid, data, length) : NULL;
    if (path) g_dbus_method_invocation_return_value(call, g_variant_new("(s)", path));
    else fail(call, "Unavailable", "The screenshot could not be written.");
    g_free(path); g_free(root); g_variant_unref(bytes);
}

static void method_call(GDBusConnection *bus, const char *sender, const char *object,
                        const char *interface, const char *method, GVariant *parameters,
                        GDBusMethodInvocation *call, gpointer data)
{
    (void) bus; (void) object; (void) interface;
    Service *service = data;
    if (g_str_equal(method, "OpenFile") || g_str_equal(method, "OpenFiles")
        || g_str_equal(method, "SaveFile") || g_str_equal(method, "SelectDirectory") || g_str_equal(method, "CreateFile")) {
        open_request(service, sender, method, parameters, call); return;
    }
    if (g_str_equal(method, "RegisterBackend")) {
        guint uid = 0, pid = 0;
        char *executable = NULL;
        struct passwd *ocean = service->test_mode ? NULL : getpwnam("ocean");
        guint backend_uid = service->test_mode ? getuid() : (ocean ? ocean->pw_uid : G_MAXUINT);
        gboolean okay = credentials(service, sender, &uid, &pid)
            && (service->test_mode || ocean) && uid == backend_uid
            && (service->test_mode
                ? ((executable = executable_for_pid(pid)) && g_str_equal(executable, service->backend_executable))
                : openwave_current_shell(uid, pid));
        g_free(executable);
        if (!okay) { fail(call, "Unauthorized", "Only the current shell may provide the file chooser."); return; }
        if (service->backend_sender && !g_str_equal(sender, service->backend_sender)) {
            fail(call, "Busy", "A file chooser backend is already registered."); return;
        }
        g_free(service->backend_sender);
        service->backend_sender = g_strdup(sender);
        g_message("portal: backend authenticated uid=%u pid=%u", uid, pid);
        g_dbus_method_invocation_return_value(call, NULL); return;
    }
    if (g_str_equal(method, "NextRequest")) {
        if (!is_backend(service, sender)) {
            fail(call, "Unauthorized", "Only the registered backend can read requests."); return;
        }
        Request *next = NULL;
        for (GList *node = service->requests->head; node; node = node->next) {
            Request *candidate = node->data;
            if (candidate->status == PENDING && strcmp(candidate->mode, "CreateFile") && (service->test_mode || candidate->lease)) { next = candidate; break; }
        }
        GVariantBuilder options;
        g_variant_builder_init(&options, G_VARIANT_TYPE("a{sv}"));
        if (next) {
            g_variant_builder_add(&options, "{sv}", "title", g_variant_new_string(next->title));
            g_variant_builder_add(&options, "{sv}", "muted_title", g_variant_new_string(next->muted_title));
            g_variant_builder_add(&options, "{sv}", "primary_title", g_variant_new_string(next->primary_title));
            g_variant_builder_add(&options, "{sv}", "initial_directory", g_variant_new_string(next->initial));
            g_variant_builder_add(&options, "{sv}", "user_root", g_variant_new_string(next->root));
            g_variant_builder_add(&options, "{sv}", "suggested_filename", g_variant_new_string(next->suggested));
            g_variant_builder_add(&options, "{sv}", "parent_window", g_variant_new_string(next->parent));
            g_variant_builder_add(&options, "{sv}", "request_identifier", g_variant_new_string(next->request_identifier));
            g_variant_builder_add(&options, "{sv}", "application_id", g_variant_new_string(next->application));
            g_variant_builder_add(&options, "{sv}", "image_sources", g_variant_new_boolean(next->image_sources));
            g_variant_builder_add(&options, "{sv}", "image_source", g_variant_new_string(next->image_source));
            const char *empty_mimes[] = { NULL };
            g_variant_builder_add(&options, "{sv}", "mime_types",
                g_variant_new_strv(next->mime_types
                    ? (const char * const *) next->mime_types : empty_mimes, -1));
        }
        g_dbus_method_invocation_return_value(call,
            g_variant_new("(os@a{sv})", next ? next->id : "/",
                next ? next->mode : "", g_variant_builder_end(&options)));
        return;
    }
    if (g_str_equal(method, "SaveScreenshot")) {
        save_screenshot(service, sender, parameters, call); return;
    }
    const char *id = NULL;
    g_variant_get_child(parameters, 0, "&o", &id);
    Request *request = find_request(service, id);
    if (!request) { fail(call, "UnknownRequest", "No such file chooser request."); return; }
    if (!strcmp(method, "ListGallery") || !strcmp(method, "OpenGalleryItem") || !strcmp(method, "CompleteGalleryRequest")) {
        gallery_method(service, request, sender, method, parameters, call); return;
    }
    if (g_str_equal(method, "ListFolder")) {
        list_folder(service, request, sender, parameters, call); return;
    }
    if (g_str_equal(method, "CompleteRequest")) {
        if (!service->test_mode && !request->lease) { fail(call, "PermissionDenied", "This request has no permission grant."); return; }
        if (!is_backend(service, sender)) {
            fail(call, "Unauthorized", "Only the registered backend can complete requests."); return;
        }
        guint status = 0;
        char **paths = NULL;
        g_variant_get(parameters, "(&ou^as)", &id, &status, &paths);
        if (request->status != PENDING || (status != SELECTED && status != CANCELLED)
            || (status == SELECTED && (!paths || !paths[0]))
            || (paths && g_strv_length(paths) > (g_str_equal(request->mode, "OpenFiles") ? 32u : 1u))) {
            fail(call, "InvalidRequest", "Invalid completion state or selection count.");
            g_strfreev(paths); return;
        }
        if (status == SELECTED) {
            for (char **entry = paths; *entry; ++entry) {
                char *canonical = validated_path(request, *entry,
                    g_str_equal(request->mode, "SaveFile"));
                if (!canonical) {
                    fail(call, "InvalidSelection", "Selection is outside authorized storage or has the wrong type.");
                    g_ptr_array_set_size(request->paths, 0);
                    g_strfreev(paths); return;
                }
                g_ptr_array_add(request->paths, canonical);
            }
        }
        g_strfreev(paths);
        end_request(service, request, status, NULL);
        g_dbus_method_invocation_return_value(call, NULL); return;
    }
    if (!g_str_equal(sender, request->sender)) {
        fail(call, "Unauthorized", "Only the requesting application can use this request."); return;
    }
    if (g_str_equal(method, "DirectoryToken")) {
        if (request->status != SELECTED || strcmp(request->mode, "SelectDirectory") || !request->lease) {
            fail(call, "InvalidRequest", "No selected directory grant is available."); return;
        }
        char *token = remember_directory(service, request);
        if (!token) { fail(call, "Unavailable", "Could not retain the selected directory."); return; }
        g_dbus_method_invocation_return_value(call, g_variant_new("(s)", token)); g_free(token); return;
    }
    if (g_str_equal(method, "CancelRequest")) {
        end_request(service, request, CANCELLED, NULL);
        g_dbus_method_invocation_return_value(call, NULL); return;
    }
    if (g_str_equal(method, "GetStatus")) {
        g_dbus_method_invocation_return_value(call,
            g_variant_new("(us)", request->status, request->error ? request->error : ""));
        return;
    }
    if (g_str_equal(method, "TakeResult")) {
        return_result(service, request, call); return;
    }
    fail(call, "InvalidRequest", "Unknown file chooser method.");
}

static void name_owner_changed(GDBusConnection *bus, const char *sender,
                               const char *object, const char *interface,
                               const char *signal, GVariant *parameters,
                               gpointer data)
{
    (void) bus; (void) sender; (void) object; (void) interface; (void) signal;
    Service *service = data;
    const char *name, *old_owner, *new_owner;
    g_variant_get(parameters, "(&s&s&s)", &name, &old_owner, &new_owner);
    if (!strcmp(name, "org.openwave.Permissions") && *old_owner) {
        for (GList *node = service->requests->head; node; node = node->next) {
            Request *request = node->data;
            if (request->status == PENDING || request->status == SELECTED) {
                request->status = PENDING; end_request(service, request, FAILED, "The permission service restarted.");
            }
        }
    }
    if (*new_owner || !*old_owner) return;
    if (service->backend_sender && g_str_equal(name, service->backend_sender)) {
        g_clear_pointer(&service->backend_sender, g_free);
        for (GList *node = service->requests->head; node; node = node->next)
            end_request(service, node->data, FAILED, "The file chooser backend closed.");
    }
    for (GList *node = service->requests->head; node;) {
        GList *next = node->next;
        Request *request = node->data;
        if (g_str_equal(name, request->sender)) discard_request(service, request);
        node = next;
    }
}

static const GDBusInterfaceVTable vtable = { .method_call = method_call };

static void name_lost(GDBusConnection *, const char *name, gpointer data)
{
    g_printerr("openwave-portal: lost or could not acquire %s\n", name);
    g_main_loop_quit(((Service *) data)->loop);
}

int main(int argc, char **argv)
{
    if (geteuid() == 0 && setgroups(0, NULL)) {
        g_printerr("openwave-portal: could not drop supplementary groups\n");
        return 1;
    }
#ifndef PORTAL_TESTING
    if (argc != 1) return 2;
#endif
    if (argc != 1 && (argc != 4 || !g_str_equal(argv[1], "--test-root"))) {
        g_printerr("usage: openwave-portal [--test-root ROOT BACKEND_EXECUTABLE]\n");
        return 2;
    }
    Service service = { .requests = g_queue_new(),
        .root_prefix = argc == 4 ? argv[2] : "/",
        .backend_executable = argc == 4 ? argv[3] : "/System/Applications/com.openwave.shell/bin/ocean-launcher",
        .test_mode = argc == 4 };
    GError *error = NULL;
    service.bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &error);
    if (!service.bus) {
        g_printerr("openwave-portal: system bus unavailable: %s\n", error->message);
        return 1;
    }
    GDBusNodeInfo *node = openwave_xml_load_dbus_interface(IFACE, &error);
    if (!node || !g_dbus_connection_register_object(service.bus, PATH,
            node->interfaces[0], &vtable,
            &service, NULL, &error)) {
        g_printerr("openwave-portal: registration failed: %s\n", error->message);
        return 1;
    }
    service.loop = g_main_loop_new(NULL, FALSE);
    g_dbus_connection_signal_subscribe(service.bus, "org.freedesktop.DBus",
        "org.freedesktop.DBus", "NameOwnerChanged", "/org/freedesktop/DBus",
        NULL, G_DBUS_SIGNAL_FLAGS_NONE, name_owner_changed, &service, NULL);
    g_bus_own_name_on_connection(service.bus, BUS, G_BUS_NAME_OWNER_FLAGS_NONE,
                                 NULL, name_lost, &service, NULL);
    g_main_loop_run(service.loop);
    return 0;
}
