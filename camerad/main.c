#define _GNU_SOURCE
#include "album.h"
#include "device.h"
#include "picture.h"
#include <OpenWave/OpenWaveIdentity.h>
#include <OpenWave/OpenWaveXml.h>
#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <glib-unix.h>
#include <math.h>
#include <pwd.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#define BUS_NAME "org.openwave.Camera"
#define OBJECT_PATH "/org/openwave/Camera"
#define INTERFACE "org.openwave.Camera1"
#define CAMERA_APPLICATION "com.openwave.camera"
#ifndef CAMERA_TRASH
#define CAMERA_TRASH "/System/Services/openwave-trash"
#endif
#define SLOTS 4
#define MOST_ZOOM 8
/* A camera that has just changed its size needs some pictures until they look right. */
#define SETTLING 4
#define PICTURE_MS 6000

typedef struct Session Session;
typedef struct {
    GDBusConnection *bus;
    GMainLoop *loop;
    Session *session;
    guint announcement;
    int exit_code;
} Service;

typedef struct {
    GDBusMethodInvocation *call;
    double aspect, zoom;
    guint skip, timeout;
} Shot;

/* One application has the camera at a time: the one that asked last. */
struct Session {
    Service *service;
    char *sender;
    Camera *camera;
    CameraMode view, still;
    gboolean taking_still;
    guint8 *memory;
    gsize picture_bytes;
    int events;
    guint events_watch;
    gboolean used[SLOTS];
    int last;
    guint32 sequence;
    double light;
    guint8 curve[256];
    Shot *shot;
};

typedef struct { guint32 slot, sequence; gint64 time; } Event;

/* What a picture needs after the camera has taken it, in a thread of its own */
typedef struct {
    guint8 *pixels;
    guint width, height;
    double aspect, zoom;
    int file;
} Development;

static void fail(GDBusMethodInvocation *call, const char *kind, const char *message)
{
    g_autofree char *name = g_strconcat(BUS_NAME ".", kind, NULL);
    g_dbus_method_invocation_return_dbus_error(call, name, message);
}

static char *supervised_service(Service *service, const char *name, const char *pidfile)
{
#ifdef CAMERA_TESTING
    (void)service; (void)pidfile;
    return g_strdup(name);
#else
    return openwave_service_owner(service->bus, name, pidfile, NULL);
#endif
}

/* What permissiond knows about this application and the camera: granted, denied, not-determined or restricted */
static char *permission(Service *service, const char *sender)
{
    g_autofree char *owner = supervised_service(service, "org.openwave.Permissions", "/run/openwave/permissiond.pid");
    g_autofree char *correlation = g_uuid_string_random();
    GVariant *reply = owner ? g_dbus_connection_call_sync(service->bus, owner, "/org/openwave/Permissions", "org.openwave.Permissions1",
        "QueryFor", g_variant_new("(sss)", sender, "camera", correlation), G_VARIANT_TYPE("(ss)"),
        G_DBUS_CALL_FLAGS_NONE, 3000, NULL, NULL) : NULL;
    if (!reply) return g_strdup("restricted");
    const char *same = NULL, *state = NULL;
    g_variant_get(reply, "(&s&s)", &same, &state);
    char *result = g_strdup(!strcmp(same, correlation) ? state : "restricted");
    g_variant_unref(reply);
    return result;
}

static gboolean from_camera_application(Service *service, const char *sender)
{
    g_autofree char *owner = supervised_service(service, "org.openwave.Applications", "/run/openwave/appd.pid");
    GVariant *reply = owner ? g_dbus_connection_call_sync(service->bus, owner, "/org/openwave/Applications", "org.openwave.Applications1",
        "ResolveCaller", g_variant_new("(s)", sender), G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NONE, 3000, NULL, NULL) : NULL;
    if (!reply) return FALSE;
    g_autoptr(GVariant) identity = g_variant_get_child_value(reply, 0);
    const char *application = NULL;
    const gboolean okay = g_variant_lookup(identity, "appId", "&s", &application) && !strcmp(application, CAMERA_APPLICATION);
    g_variant_unref(reply);
    return okay;
}

static void development_free(gpointer data)
{
    Development *development = data;
    g_free(development->pixels);
    if (development->file >= 0) close(development->file);
    g_free(development);
}

static void develop(GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
    (void)source; (void)cancel;
    Development *work = data;
    guint width, height;
    gsize length = 0;
    GError *error = NULL;
    guint8 *part = picture_crop(work->pixels, work->width, work->height, work->aspect, work->zoom, &width, &height);
    guint8 *encoded = picture_encode(part, width, height, &length);
    g_free(part);
    char *name = encoded ? album_save(encoded, length, &work->file, &error) : NULL;
    free(encoded);
    if (name) g_task_return_pointer(task, name, g_free);
    else if (error) g_task_return_error(task, error);
    else g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED, "The picture could not be saved");
}

static void developed(GObject *source, GAsyncResult *result, gpointer data)
{
    (void)source;
    GDBusMethodInvocation *call = data;
    Development *work = g_task_get_task_data(G_TASK(result));
    GError *error = NULL;
    g_autofree char *name = g_task_propagate_pointer(G_TASK(result), &error);
    if (!name) {
        g_warning("camerad: %s", error->message);
        fail(call, "Failed", error->message);
        g_clear_error(&error);
        return;
    }
    g_autoptr(GUnixFDList) files = g_unix_fd_list_new();
    g_unix_fd_list_append(files, work->file, NULL);
    g_dbus_method_invocation_return_value_with_unix_fd_list(call, g_variant_new("(sh)", name, 0), files);
}

static void session_close(Session *session);
static void on_frame(const guint8 *data, gsize size, gpointer user);

static void shot_end(Session *session, const char *problem)
{
    Shot *shot = g_steal_pointer(&session->shot);
    if (!shot) return;
    if (shot->timeout) g_source_remove(shot->timeout);
    if (problem) fail(shot->call, "Failed", problem);
    g_free(shot);
}

static gboolean start_view(Session *session)
{
    GError *error = NULL;
    CameraMode mode = session->view;
    session->taking_still = FALSE;
    /* The application has memory for pictures of the first size. */
    if (camera_start(session->camera, &mode, on_frame, session, &error)
        && mode.width == session->view.width && mode.height == session->view.height) {
        session->view.stride = mode.stride;
        return TRUE;
    }
    g_warning("camerad: no view after a picture: %s", error ? error->message : "another size");
    g_clear_error(&error);
    return FALSE;
}

static gboolean shot_late(gpointer data)
{
    Session *session = data;
    session->shot->timeout = 0;
    shot_end(session, "The camera took no picture");
    if (session->taking_still) {
        camera_stop(session->camera);
        if (!start_view(session)) session_close(session);
    }
    return G_SOURCE_REMOVE;
}

/* FALSE when the session has to end */
static gboolean take(Session *session, const guint8 *data, gsize size)
{
    Shot *shot = session->shot;
    const CameraMode *mode = session->taking_still ? &session->still : &session->view;
    if (shot->skip) { --shot->skip; return TRUE; }
    guint8 *pixels = g_malloc((gsize)mode->width * mode->height * PICTURE_BYTES);
    /* A damaged picture: the next one may be good. */
    if (!picture_convert(mode, data, size, pixels)) { g_free(pixels); return TRUE; }
    if (session->light != 0) picture_apply(session->curve, pixels, (gsize)mode->width * mode->height);
    Development *work = g_new0(Development, 1);
    *work = (Development){pixels, mode->width, mode->height, shot->aspect, shot->zoom, -1};
    GTask *task = g_task_new(NULL, NULL, developed, shot->call);
    g_task_set_task_data(task, work, development_free);
    g_task_run_in_thread(task, develop);
    g_object_unref(task);
    shot_end(session, NULL);
    if (!session->taking_still) return TRUE;
    camera_stop(session->camera);
    return start_view(session);
}

static void show(Session *session, const guint8 *data, gsize size)
{
    guint slot = 0;
    while (slot < SLOTS && session->used[slot]) ++slot;
    if (slot == SLOTS) return;
    guint8 *pixels = session->memory + slot * session->picture_bytes;
    if (!picture_convert(&session->view, data, size, pixels)) return;
    if (session->light != 0) picture_apply(session->curve, pixels, (gsize)session->view.width * session->view.height);
    const Event event = {slot, ++session->sequence, g_get_monotonic_time()};
    if (send(session->events, &event, sizeof(event), MSG_DONTWAIT | MSG_NOSIGNAL) != sizeof(event)) return;
    session->used[slot] = TRUE;
    session->last = (int)slot;
}

static gboolean close_later(gpointer data)
{
    Session *session = data;
    if (session->service->session == session) session_close(session);
    return G_SOURCE_REMOVE;
}

static void on_frame(const guint8 *data, gsize size, gpointer user)
{
    Session *session = user;
    if (!data) { g_message("camerad: the camera is gone"); session_close(session); return; }
    if (!session->taking_still) show(session, data, size);
    /* The camera is in the middle of giving this picture, so it can't be closed yet. */
    if (session->shot && !take(session, data, size)) g_idle_add(close_later, session);
}

static gboolean on_event(gint fd, GIOCondition condition, gpointer data)
{
    Session *session = data;
    guint32 slot;
    ssize_t count;
    while ((count = recv(fd, &slot, sizeof(slot), MSG_DONTWAIT)) == sizeof(slot)) if (slot < SLOTS) session->used[slot] = FALSE;
    if (count < 0 && errno == EAGAIN && !(condition & (G_IO_HUP | G_IO_ERR))) return G_SOURCE_CONTINUE;
    session->events_watch = 0;
    session_close(session);
    return G_SOURCE_REMOVE;
}

static void session_close(Session *session)
{
    g_message("camerad: %s has stopped using the camera", session->sender);
    session->service->session = NULL;
    g_idle_remove_by_data(session);
    shot_end(session, "The camera was closed");
    camera_close(session->camera);
    if (session->events_watch) g_source_remove(session->events_watch);
    if (session->events >= 0) close(session->events);
    if (session->memory) munmap(session->memory, session->picture_bytes * SLOTS);
    g_free(session->sender);
    g_free(session);
}

/* Memory that the application can only read. It gets its own descriptor, which doesn't allow writing either. */
static int shared_memory(Session *session)
{
    const gsize size = session->picture_bytes * SLOTS;
    int memory = memfd_create("camera", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (memory < 0) return -1;
    void *mapped = ftruncate(memory, (off_t)size) ? MAP_FAILED : mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, memory, 0);
    if (mapped != MAP_FAILED) session->memory = mapped;
    g_autofree char *path = g_strdup_printf("/proc/self/fd/%d", memory);
    int readable = mapped == MAP_FAILED || fcntl(memory, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_FUTURE_WRITE | F_SEAL_SEAL)
        ? -1 : open(path, O_RDONLY | O_CLOEXEC);
    close(memory);
    return readable;
}

static void open_camera(Service *service, const char *sender, const char *id, GDBusMethodInvocation *call)
{
    g_autofree char *state = permission(service, sender);
    if (strcmp(state, "granted")) { fail(call, "NoAccess", "This application may not use the camera"); return; }
    if (service->session) session_close(service->session);
    GError *error = NULL;
    Session *session = g_new0(Session, 1);
    session->service = service;
    session->sender = g_strdup(sender);
    session->events = -1;
    session->last = -1;
    session->camera = camera_open(id, &error);
    int ends[2] = {-1, -1}, memory = -1;
    gboolean okay = session->camera != NULL;
    if (okay) {
        camera_modes(session->camera, &session->view, &session->still);
        const gboolean same = session->view.width == session->still.width && session->view.height == session->still.height;
        okay = camera_start(session->camera, &session->view, on_frame, session, &error);
        if (same) session->still = session->view;
    }
    if (okay) {
        session->picture_bytes = (gsize)session->view.width * session->view.height * PICTURE_BYTES;
        memory = shared_memory(session);
        okay = memory >= 0 && !socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ends);
        if (!okay) g_set_error(&error, G_IO_ERROR, G_IO_ERROR_FAILED, "No memory for the camera: %s", g_strerror(errno));
    }
    session->events = ends[0];
    service->session = session;
    if (!okay) {
        g_warning("camerad: %s", error->message);
        fail(call, "Failed", error->message);
        g_clear_error(&error);
        if (memory >= 0) close(memory);
        session_close(session);
        return;
    }
    session->events_watch = g_unix_fd_add(session->events, G_IO_IN | G_IO_HUP | G_IO_ERR, on_event, session);
    g_message("camerad: %s uses the camera %s: %ux%u, %.0f pictures in a second", sender, id,
              session->view.width, session->view.height, session->view.rate);
    GVariantBuilder stream;
    g_variant_builder_init(&stream, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&stream, "{sv}", "width", g_variant_new_uint32(session->view.width));
    g_variant_builder_add(&stream, "{sv}", "height", g_variant_new_uint32(session->view.height));
    g_variant_builder_add(&stream, "{sv}", "stride", g_variant_new_uint32(session->view.width * PICTURE_BYTES));
    g_variant_builder_add(&stream, "{sv}", "slots", g_variant_new_uint32(SLOTS));
    g_autoptr(GUnixFDList) files = g_unix_fd_list_new();
    g_unix_fd_list_append(files, memory, NULL);
    g_unix_fd_list_append(files, ends[1], NULL);
    close(memory);
    close(ends[1]);
    g_dbus_method_invocation_return_value_with_unix_fd_list(call, g_variant_new("(a{sv}hh)", &stream, 0, 1), files);
}

static void take_picture(Session *session, GVariant *options, GDBusMethodInvocation *call)
{
    double aspect = (double)session->view.width / session->view.height, zoom = 1;
    g_variant_lookup(options, "aspect", "d", &aspect);
    g_variant_lookup(options, "zoom", "d", &zoom);
    if (!(aspect >= 0.1 && aspect <= 10 && zoom >= 1 && zoom <= MOST_ZOOM)) {
        fail(call, "InvalidRequest", "The aspect or the zoom is out of range"); return;
    }
    if (session->shot) { fail(call, "Busy", "The camera is still taking the last picture"); return; }
    session->shot = g_new0(Shot, 1);
    *session->shot = (Shot){call, aspect, zoom, 0, 0};
    session->shot->timeout = g_timeout_add(PICTURE_MS, shot_late, session);
    if (session->still.width == session->view.width && session->still.height == session->view.height) return;
    camera_stop(session->camera);
    GError *error = NULL;
    session->taking_still = TRUE;
    session->shot->skip = SETTLING;
    if (camera_start(session->camera, &session->still, on_frame, session, &error)) return;
    /* Then it is a picture as large as the view. */
    g_warning("camerad: no large picture: %s", error->message);
    g_clear_error(&error);
    session->still = session->view;
    session->shot->skip = 0;
    if (!start_view(session)) session_close(session);
}

static void list_cameras(GDBusMethodInvocation *call)
{
    GPtrArray *cameras = camera_list();
    GVariantBuilder list;
    g_variant_builder_init(&list, G_VARIANT_TYPE("aa{sv}"));
    for (guint i = 0; i < cameras->len; ++i) {
        const CameraInfo *info = cameras->pdata[i];
        g_variant_builder_open(&list, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&list, "{sv}", "id", g_variant_new_string(info->id));
        g_variant_builder_add(&list, "{sv}", "name", g_variant_new_string(info->name));
        g_variant_builder_add(&list, "{sv}", "facing", g_variant_new_string("external"));
        g_variant_builder_add(&list, "{sv}", "flash", g_variant_new_boolean(FALSE));
        g_variant_builder_close(&list);
    }
    g_ptr_array_free(cameras, TRUE);
    g_dbus_method_invocation_return_value(call, g_variant_new("(aa{sv})", &list));
}

static void trashed(GObject *source, GAsyncResult *result, gpointer data)
{
    GDBusMethodInvocation *call = data;
    g_autofree char *said = NULL;
    const gboolean okay = g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result, &said, NULL, NULL)
        && g_subprocess_get_successful(G_SUBPROCESS(source)) && said && g_str_has_prefix(said, "OK\t");
    if (okay) g_dbus_method_invocation_return_value(call, NULL);
    else fail(call, "Failed", "The picture could not be moved to the Trash");
}

static void trash_picture(const char *name, GDBusMethodInvocation *call)
{
    g_autofree char *path = album_path(name);
    if (!path) { fail(call, "NoPicture", "There is no such picture"); return; }
    /* .../Pictures/Camera/NAME is in the home folder */
    g_autofree char *folder = g_path_get_dirname(path), *pictures = g_path_get_dirname(folder), *home = g_path_get_dirname(pictures);
    g_autoptr(GSubprocess) helper = g_subprocess_new(G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE, NULL,
                                                     CAMERA_TRASH, home, "trash", NULL);
    if (!helper) { fail(call, "Failed", "The Trash is not available"); return; }
    /* The helper takes paths with a zero after each one. */
    g_autoptr(GBytes) paths = g_bytes_new(path, strlen(path) + 1);
    g_subprocess_communicate_async(helper, paths, NULL, trashed, call);
}

static void method(GDBusConnection *bus, const char *sender, const char *path, const char *interface, const char *name,
                   GVariant *arguments, GDBusMethodInvocation *call, gpointer data)
{
    (void)bus; (void)path; (void)interface;
    Service *service = data;
    if (!strcmp(name, "ListCameras")) {
        g_autofree char *state = permission(service, sender);
        if (!strcmp(state, "restricted")) fail(call, "NoAccess", "This application may not use the camera");
        else list_cameras(call);
        return;
    }
    if (!strcmp(name, "Open")) {
        const char *id;
        g_variant_get(arguments, "(&s)", &id);
        open_camera(service, sender, id, call);
        return;
    }
    if (g_str_has_suffix(name, "Picture") || g_str_has_suffix(name, "Pictures")) {
        if (strcmp(name, "TakePicture")) {
            if (!from_camera_application(service, sender)) {
                fail(call, "NoAccess", "Only the Camera application may see the pictures"); return;
            }
            if (!strcmp(name, "ListPictures")) {
                g_dbus_method_invocation_return_value(call, g_variant_new("(@a(sx))", album_list())); return;
            }
            const char *picture;
            g_variant_get(arguments, "(&s)", &picture);
            if (!strcmp(name, "TrashPicture")) { trash_picture(picture, call); return; }
            int file = album_open(picture);
            if (file < 0) { fail(call, "NoPicture", "There is no such picture"); return; }
            g_autoptr(GUnixFDList) files = g_unix_fd_list_new();
            g_unix_fd_list_append(files, file, NULL);
            close(file);
            g_dbus_method_invocation_return_value_with_unix_fd_list(call, g_variant_new("(h)", 0), files);
            return;
        }
    }
    Session *session = service->session;
    if (!session || strcmp(session->sender, sender)) { fail(call, "NotOpen", "This application has not opened the camera"); return; }
    if (!strcmp(name, "Close")) {
        session_close(session);
        g_dbus_method_invocation_return_value(call, NULL);
    } else if (!strcmp(name, "SetLight")) {
        double light;
        g_variant_get(arguments, "(d)", &light);
        if (!isfinite(light)) { fail(call, "InvalidRequest", "The light is not a number"); return; }
        session->light = CLAMP(light, -1, 1);
        picture_curve(session->light, session->curve);
        g_dbus_method_invocation_return_value(call, NULL);
    } else if (!strcmp(name, "Measure")) {
        double x, y;
        g_variant_get(arguments, "(dd)", &x, &y);
        if (!(x >= 0 && x <= 1 && y >= 0 && y <= 1)) { fail(call, "InvalidRequest", "This place is not in the picture"); return; }
        if (session->last >= 0) {
            session->light = picture_measure(session->memory + (gsize)session->last * session->picture_bytes,
                                             session->view.width, session->view.height, x, y, session->light);
            picture_curve(session->light, session->curve);
        }
        g_dbus_method_invocation_return_value(call, g_variant_new("(d)", session->light));
    } else if (!strcmp(name, "TakePicture")) {
        g_autoptr(GVariant) options = g_variant_get_child_value(arguments, 0);
        take_picture(session, options, call);
    }
}

static gboolean announce(gpointer data)
{
    Service *service = data;
    service->announcement = 0;
    g_dbus_connection_emit_signal(service->bus, NULL, OBJECT_PATH, INTERFACE, "CamerasChanged", NULL, NULL);
    return G_SOURCE_REMOVE;
}

/* A new camera's file is there before it may be opened, so this waits until nothing happens any more. */
static void devices_changed(GFileMonitor *monitor, GFile *file, GFile *other, GFileMonitorEvent event, gpointer data)
{
    (void)monitor; (void)other; (void)event;
    Service *service = data;
    g_autofree char *name = g_file_get_basename(file);
    if (!name || !g_str_has_prefix(name, "video")) return;
    if (service->announcement) g_source_remove(service->announcement);
    service->announcement = g_timeout_add(400, announce, service);
}

static void name_lost(GDBusConnection *bus, const char *name, gpointer data)
{
    (void)bus;
    Service *service = data;
    g_warning("camerad: %s belongs to somebody else, or the bus is gone", name);
    service->exit_code = 1;
    g_main_loop_quit(service->loop);
}

static gboolean stop(gpointer data)
{
    g_main_loop_quit(((Service *)data)->loop);
    return G_SOURCE_REMOVE;
}

int main(void)
{
    static const GDBusInterfaceVTable table = {.method_call = method};
    Service service = {.loop = g_main_loop_new(NULL, FALSE)};
    GError *error = NULL;
#ifdef CAMERA_TESTING
    album_home(g_getenv("CAMERA_HOME"));
#else
    const struct passwd *account = getpwuid(getuid());
    if (!account) { g_warning("camerad: no such user"); return 1; }
    album_home(account->pw_dir);
#endif
    service.bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &error);
    GDBusNodeInfo *node = service.bus ? openwave_xml_load_dbus_interface(INTERFACE, &error) : NULL;
    if (!node || !g_dbus_connection_register_object(service.bus, OBJECT_PATH, node->interfaces[0], &table, &service, NULL, &error)) {
        g_warning("camerad: %s", error ? error->message : "no interface");
        return 1;
    }
    g_autoptr(GFile) devices = g_file_new_for_path("/dev");
    g_autoptr(GFileMonitor) monitor = g_file_monitor_directory(devices, G_FILE_MONITOR_NONE, NULL, NULL);
    if (monitor) g_signal_connect(monitor, "changed", G_CALLBACK(devices_changed), &service);
    g_unix_signal_add(SIGTERM, stop, &service);
    g_unix_signal_add(SIGINT, stop, &service);
    guint name = g_bus_own_name_on_connection(service.bus, BUS_NAME, G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE, NULL, name_lost, &service, NULL);
    g_main_loop_run(service.loop);
    if (service.session) session_close(service.session);
    g_bus_unown_name(name);
    g_dbus_node_info_unref(node);
    g_dbus_connection_flush_sync(service.bus, NULL, NULL);
    return service.exit_code;
}
