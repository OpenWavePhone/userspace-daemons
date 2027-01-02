/* client.c WHAT: an application that uses the camera service, and everything the service asks about it. Applications are
 * granted or not by their connection here: "friend" may use the camera, "stranger" hasn't asked for it. With "serve" it only
 * answers the service's questions, and everybody may use the camera. */
#include <fcntl.h>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <math.h>
#include <stdio.h>
#include <jpeglib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static const char about[] =
    "<node><interface name='org.openwave.Permissions1'><method name='QueryFor'><arg type='s' direction='in'/><arg type='s' direction='in'/>"
    "<arg type='s' direction='in'/><arg type='s' direction='out'/><arg type='s' direction='out'/></method></interface>"
    "<interface name='org.openwave.Applications1'><method name='ResolveCaller'><arg type='s' direction='in'/>"
    "<arg type='a{sv}' direction='out'/></method></interface></node>";
static char *friend_name, *camera_name;
typedef struct { guint32 slot, sequence; gint64 time; } Event;

static void answer(GDBusConnection *bus, const char *sender, const char *path, const char *interface, const char *name,
                   GVariant *arguments, GDBusMethodInvocation *call, gpointer data)
{
    (void)bus; (void)sender; (void)path; (void)interface; (void)data;
    const char *who, *permission, *same;
    if (!strcmp(name, "QueryFor")) {
        g_variant_get(arguments, "(&s&s&s)", &who, &permission, &same);
        g_assert_cmpstr(permission, ==, "camera");
        const char *state = !friend_name || !strcmp(who, friend_name) || !strcmp(who, camera_name) ? "granted" : "denied";
        g_dbus_method_invocation_return_value(call, g_variant_new("(ss)", same, state));
        return;
    }
    g_variant_get(arguments, "(&s)", &who);
    GVariantBuilder fields;
    g_variant_builder_init(&fields, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&fields, "{sv}", "appId", g_variant_new_string(!camera_name || !strcmp(who, camera_name) ? "com.openwave.camera" : "org.example.other"));
    g_dbus_method_invocation_return_value(call, g_variant_new("(a{sv})", &fields));
}

static GDBusConnection *join(char **name)
{
    GError *error = NULL;
    GDBusConnection *bus = g_dbus_connection_new_for_address_sync(g_getenv("DBUS_SYSTEM_BUS_ADDRESS"),
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, &error);
    g_assert_no_error(error);
    if (name) *name = g_strdup(g_dbus_connection_get_unique_name(bus));
    return bus;
}

static gpointer serve(gpointer data)
{
    static const GDBusInterfaceVTable table = {.method_call = answer};
    GMainContext *context = g_main_context_new();
    g_main_context_push_thread_default(context);
    GDBusConnection *bus = join(NULL);
    GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(about, NULL);
    g_dbus_connection_register_object(bus, "/org/openwave/Permissions", node->interfaces[0], &table, NULL, NULL, NULL);
    g_dbus_connection_register_object(bus, "/org/openwave/Applications", node->interfaces[1], &table, NULL, NULL, NULL);
    for (const char *const *name = (const char *const[]){"org.openwave.Permissions", "org.openwave.Applications", NULL}; *name; ++name)
        g_variant_unref(g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
            "RequestName", g_variant_new("(su)", *name, 4u), NULL, 0, 2000, NULL, NULL));
    g_async_queue_push(data, data);
    g_main_loop_run(g_main_loop_new(context, FALSE));
    return NULL;
}

static GVariant *ask(GDBusConnection *bus, const char *method, GVariant *arguments, GUnixFDList **files, const char *problem)
{
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_with_unix_fd_list_sync(bus, "org.openwave.Camera", "/org/openwave/Camera", "org.openwave.Camera1",
        method, arguments, NULL, 0, 9000, NULL, files, NULL, &error);
    if (!problem) { g_assert_no_error(error); return reply; }
    g_assert_null(reply);
    g_autofree char *name = g_dbus_error_get_remote_error(error), *wanted = g_strconcat("org.openwave.Camera.", problem, NULL);
    g_assert_cmpstr(name, ==, wanted);
    g_clear_error(&error);
    return NULL;
}

typedef struct { guint width, height; const guint8 *pixels; gsize size; int events, memory; } Stream;

static Stream open_stream(GDBusConnection *bus, const char *camera)
{
    GUnixFDList *files = NULL;
    GVariant *reply = ask(bus, "Open", g_variant_new("(s)", camera), &files, NULL), *fields;
    Stream stream = {0};
    guint stride, slots;
    gint32 memory, events;
    g_variant_get(reply, "(@a{sv}hh)", &fields, &memory, &events);
    g_assert_true(g_variant_lookup(fields, "width", "u", &stream.width) && g_variant_lookup(fields, "height", "u", &stream.height)
                  && g_variant_lookup(fields, "stride", "u", &stride) && g_variant_lookup(fields, "slots", "u", &slots));
    g_assert_cmpuint(stride, ==, stream.width * 4);
    stream.memory = g_unix_fd_list_get(files, memory, NULL);
    stream.events = g_unix_fd_list_get(files, events, NULL);
    stream.size = (gsize)stride * stream.height * slots;
    stream.pixels = mmap(NULL, stream.size, PROT_READ, MAP_SHARED, stream.memory, 0);
    g_assert_true(stream.pixels != MAP_FAILED);
    g_object_unref(files);
    return stream;
}

static gboolean next(Stream *stream, Event *event, int wait)
{
    GPollFD poll = {stream->events, G_IO_IN, 0};
    if (g_poll(&poll, 1, wait) <= 0) return FALSE;
    return recv(stream->events, event, sizeof(*event), 0) == sizeof(*event);
}
static void done(Stream *stream, const Event *event) { g_assert_cmpint(send(stream->events, &event->slot, 4, MSG_NOSIGNAL), ==, 4); }

static const guint8 *pixel(Stream *stream, const Event *event, guint x, guint y)
{ return stream->pixels + ((gsize)event->slot * stream->height * stream->width + y * stream->width + x) * 4; }

static void view(GDBusConnection *bus)
{
    Stream stream = open_stream(bus, "video0");
    Event event;
    g_assert_cmpuint(stream.width, ==, 320);
    for (guint i = 1; i <= 20; ++i) {
        g_assert_true(next(&stream, &event, 3000));
        g_assert_cmpuint(event.sequence, ==, i);
        const guint8 *red = pixel(&stream, &event, 10, 120), *blue = pixel(&stream, &event, 300, 120);
        g_assert_true(red[2] > 240 && red[0] < 10 && blue[0] > 240 && blue[2] < 10);
        done(&stream, &event);
    }
    /* Somebody who keeps every picture gets no more, and the service doesn't write into them. */
    guint kept = 0;
    while (next(&stream, &event, 300)) ++kept;
    g_assert_cmpuint(kept, ==, 4);
    done(&stream, &event);
    g_assert_true(next(&stream, &event, 3000));
    /* Nobody can write into the pictures. */
    g_assert_true(mmap(NULL, stream.size, PROT_READ | PROT_WRITE, MAP_SHARED, stream.memory, 0) == MAP_FAILED);
    g_autofree char *again = g_strdup_printf("/proc/self/fd/%d", stream.memory);
    int writable = open(again, O_RDWR);
    g_assert_true(writable < 0 || mmap(NULL, stream.size, PROT_READ | PROT_WRITE, MAP_SHARED, writable, 0) == MAP_FAILED);
    g_assert_true(writable < 0 || ftruncate(writable, 0));
    g_variant_unref(ask(bus, "Close", NULL, NULL, NULL));
    while (next(&stream, &event, 3000)) { }
    ask(bus, "Close", NULL, NULL, "NotOpen");
}

static void strangers(GDBusConnection *stranger, GDBusConnection *other)
{
    ask(stranger, "Open", g_variant_new("(s)", "video0"), NULL, "NoAccess");
    ask(stranger, "TakePicture", g_variant_new_parsed("(@a{sv} {},)"), NULL, "NotOpen");
    ask(other, "Open", g_variant_new("(s)", "video9"), NULL, "Failed");
    ask(other, "Open", g_variant_new("(s)", "../video0"), NULL, "Failed");
    for (const char *const *name = (const char *const[]){"ListPictures", "OpenPicture", "TrashPicture", NULL}; *name; ++name)
        ask(other, *name, strcmp(*name, "ListPictures") ? g_variant_new("(s)", "IMG_20270102_225012.jpg") : NULL, NULL, "NoAccess");
    Stream stream = open_stream(other, "video0");
    ask(stranger, "Close", NULL, NULL, "NotOpen");
    Event event;
    g_assert_true(next(&stream, &event, 3000));
}

static void take(GDBusConnection *bus, const char *options, guint width, guint height, int red, int blue)
{
    GUnixFDList *files = NULL;
    GVariant *reply = ask(bus, "TakePicture", g_variant_new_parsed(options), &files, NULL);
    const char *name;
    gint32 index;
    g_variant_get(reply, "(&sh)", &name, &index);
    g_autofree char *path = g_build_filename(g_getenv("CAMERA_HOME"), "Pictures", "Camera", name, NULL);
    struct stat info, same;
    int file = g_unix_fd_list_get(files, index, NULL);
    g_assert_true(!stat(path, &info) && !fstat(file, &same) && info.st_ino == same.st_ino && (info.st_mode & 0777) == 0600);
    g_assert_cmpint(fcntl(file, F_GETFL) & O_ACCMODE, ==, O_RDONLY);
    FILE *in = fdopen(file, "rb");
    struct jpeg_decompress_struct jpeg;
    struct jpeg_error_mgr problems;
    jpeg.err = jpeg_std_error(&problems);
    jpeg_create_decompress(&jpeg);
    jpeg_stdio_src(&jpeg, in);
    jpeg_read_header(&jpeg, TRUE);
    jpeg_start_decompress(&jpeg);
    g_assert_cmpuint(jpeg.output_width, ==, width);
    g_assert_cmpuint(jpeg.output_height, ==, height);
    g_autofree guint8 *line = g_malloc((gsize)width * 3);
    while (jpeg.output_scanline < height / 2) jpeg_read_scanlines(&jpeg, &line, 1);
    g_assert_cmpint(ABS(line[3] - red), <=, 12);
    g_assert_cmpint(ABS(line[(width - 2) * 3 + 2] - blue), <=, 12);
    jpeg_abort_decompress(&jpeg);
    jpeg_destroy_decompress(&jpeg);
    fclose(in);
    g_variant_unref(reply);
    g_object_unref(files);
}

static void pictures(GDBusConnection *bus)
{
    Stream stream = open_stream(bus, "video0");
    Event event;
    g_assert_true(next(&stream, &event, 3000));
    done(&stream, &event);
    /* The large size, although the view is small */
    take(bus, "({'aspect': <0.75>},)", 360, 480, 255, 255);
    take(bus, "({'aspect': <1.0>, 'zoom': <4.0>},)", 480, 480, 255, 255);
    take(bus, "(@a{sv} {},)", 640, 480, 255, 255);
    g_assert_true(next(&stream, &event, 3000));
    for (const char *const *bad = (const char *const[]){"({'aspect': <0.0>},)", "({'zoom': <0.5>},)", "({'zoom': <99.0>},)", NULL}; *bad; ++bad)
        ask(bus, "TakePicture", g_variant_new_parsed(*bad), NULL, "InvalidRequest");
    /* The view goes on in its own size. */
    done(&stream, &event);
    for (guint i = 0; i < 6; ++i) {
        g_assert_true(next(&stream, &event, 3000));
        g_assert_true(pixel(&stream, &event, 310, 230)[0] > 240);
        done(&stream, &event);
    }
    Stream small = open_stream(bus, "video2");
    g_assert_cmpuint(small.width, ==, 160);
    while (next(&stream, &event, 3000)) { }
    take(bus, "(@a{sv} {},)", 160, 120, 255, 255);
}

static void light(GDBusConnection *bus)
{
    Stream stream = open_stream(bus, "video2");
    Event event;
    double value;
    g_assert_true(next(&stream, &event, 3000));
    done(&stream, &event);
    GVariant *reply = ask(bus, "Measure", g_variant_new("(dd)", 0.5, 0.02), NULL, NULL); /* black */
    g_variant_get(reply, "(d)", &value);
    g_assert_cmpfloat(value, >, 0.5);
    reply = ask(bus, "Measure", g_variant_new("(dd)", 0.25, 0.5), NULL, NULL); /* red, which is dark, too */
    g_variant_get(reply, "(d)", &value);
    g_assert_cmpfloat(value, >, 0.1);
    ask(bus, "Measure", g_variant_new("(dd)", 1.5, 0.5), NULL, "InvalidRequest");
    ask(bus, "SetLight", g_variant_new("(d)", NAN), NULL, "InvalidRequest");
    g_variant_unref(ask(bus, "SetLight", g_variant_new("(d)", -0.5), NULL, NULL));
}

static void takeover(GDBusConnection *first, GDBusConnection *second)
{
    Event event;
    Stream one = open_stream(first, "video0"), two = open_stream(second, "video2");
    while (next(&one, &event, 3000)) { }
    g_assert_true(next(&two, &event, 3000));
    done(&two, &event);
    ask(first, "SetLight", g_variant_new("(d)", 0.0), NULL, "NotOpen");
    /* Leaving is enough to turn it off. */
    close(two.events);
    for (guint i = 0; i < 40; ++i) g_usleep(5000);
    ask(second, "SetLight", g_variant_new("(d)", 0.0), NULL, "NotOpen");
}

static void unplugged(GDBusConnection *bus)
{
    Stream stream = open_stream(bus, "video0");
    Event event;
    g_autofree char *gone = g_build_filename(g_getenv("CAMERA_HOME"), "gone", NULL);
    g_assert_true(g_file_set_contents(gone, "", 0, NULL));
    while (next(&stream, &event, 3000)) done(&stream, &event);
    unlink(gone);
    ask(bus, "TakePicture", g_variant_new_parsed("(@a{sv} {},)"), NULL, "NotOpen");
    g_assert_true(next(&(Stream){.events = open_stream(bus, "video0").events}, &event, 3000));
}

static void album(GDBusConnection *bus)
{
    GUnixFDList *files = NULL;
    const char *name;
    gint64 when, before = G_MAXINT64;
    guint count = 0;
    g_autofree char *newest = NULL;
    GVariant *reply = ask(bus, "ListPictures", NULL, NULL, NULL);
    GVariantIter *iterator;
    g_variant_get(reply, "(a(sx))", &iterator);
    while (g_variant_iter_next(iterator, "(&sx)", &name, &when)) {
        g_assert_true(g_str_has_prefix(name, "IMG_") && when <= before);
        if (!count++) newest = g_strdup(name);
        before = when;
    }
    g_assert_cmpuint(count, ==, 4);
    ask(bus, "OpenPicture", g_variant_new("(s)", newest), &files, NULL);
    char start[3];
    int file = g_unix_fd_list_get(files, 0, NULL);
    g_assert_true(read(file, start, 3) == 3 && !memcmp(start, "\xff\xd8\xff", 3));
    for (const char *const *bad = (const char *const[]){"../../secret.jpg", "secret.jpg", "IMG_20270102_225012.jpg", "IMG_20200101_000000.jpg", "", NULL}; *bad; ++bad) {
        ask(bus, "OpenPicture", g_variant_new("(s)", *bad), NULL, "NoPicture");
        ask(bus, "TrashPicture", g_variant_new("(s)", *bad), NULL, "NoPicture");
    }
    g_variant_unref(ask(bus, "TrashPicture", g_variant_new("(s)", newest), NULL, NULL));
    ask(bus, "OpenPicture", g_variant_new("(s)", newest), NULL, "NoPicture");
}

int main(int count, char **words)
{
    const char *what = count > 1 ? words[1] : "";
    if (!strcmp(what, "serve")) { serve(g_async_queue_new()); return 1; }
    GDBusConnection *other = join(&friend_name), *camera = join(&camera_name), *stranger = join(NULL);
    GAsyncQueue *ready = g_async_queue_new();
    g_thread_new("services", serve, ready);
    g_async_queue_pop(ready);
    if (!strcmp(what, "view")) view(other);
    else if (!strcmp(what, "strangers")) strangers(stranger, other);
    else if (!strcmp(what, "pictures")) pictures(other);
    else if (!strcmp(what, "light")) light(other);
    else if (!strcmp(what, "takeover")) takeover(other, camera);
    else if (!strcmp(what, "unplugged")) unplugged(other);
    else if (!strcmp(what, "album")) album(camera);
    else return 2;
    return 0;
}
