/* client.c WHAT: applications that use the contacts service, and everything the service asks about them. Here an application's
 * connection decides what it may do: "own" is the Contacts application, "writer" and "reader" have the user's permission, and
 * "stranger" has none. With "serve" it only answers the service's questions, and everybody may do everything, unless there is a
 * file "reader" or "stranger" in the folder. */
#include <fcntl.h>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static const char about[] =
    "<node><interface name='org.openwave.Permissions1'><method name='QueryFor'><arg type='s' direction='in'/><arg type='s' direction='in'/>"
    "<arg type='s' direction='in'/><arg type='s' direction='out'/><arg type='s' direction='out'/></method></interface>"
    "<interface name='org.openwave.Applications1'><method name='ResolveCaller'><arg type='s' direction='in'/>"
    "<arg type='a{sv}' direction='out'/></method></interface></node>";
static char *own_name, *writer_name, *reader_name;
static GDBusConnection *own, *writer, *reader, *stranger;
static const char picture[] = "\x89PNG\r\n\x1a\nnot really", other_picture[] = "\xff\xd8\xff\xe0 another one";

static void answer(GDBusConnection *bus, const char *sender, const char *path, const char *interface, const char *name,
                   GVariant *arguments, GDBusMethodInvocation *call, gpointer data)
{
    (void)bus; (void)sender; (void)path; (void)interface; (void)data;
    const char *who, *permission, *same;
    if (!strcmp(name, "QueryFor")) {
        g_variant_get(arguments, "(&s&s&s)", &who, &permission, &same);
        g_assert_true(g_str_has_prefix(permission, "contacts."));
        const gboolean granted = !own_name ? !strcmp(permission, "contacts.read") && !access("reader", F_OK)
            : !strcmp(who, !strcmp(permission, "contacts.write") ? writer_name : reader_name);
        g_dbus_method_invocation_return_value(call, g_variant_new("(ss)", same, granted ? "granted" : "not-determined"));
        return;
    }
    g_variant_get(arguments, "(&s)", &who);
    GVariantBuilder fields;
    g_variant_builder_init(&fields, G_VARIANT_TYPE("a{sv}"));
    const gboolean is_own = own_name ? !strcmp(who, own_name) : access("stranger", F_OK) && access("reader", F_OK);
    g_variant_builder_add(&fields, "{sv}", "appId", g_variant_new_string(is_own ? "com.openwave.contacts" : "org.example.other"));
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

/* The answer, or the error when problem names it. file is sent along, and files gets what comes back. */
static GVariant *ask_with(GDBusConnection *bus, const char *method, GVariant *arguments, int file, GUnixFDList **files, const char *problem)
{
    GError *error = NULL;
    g_autoptr(GUnixFDList) sent = file >= 0 ? g_unix_fd_list_new_from_array((int[]){dup(file)}, 1) : NULL;
    GVariant *reply = g_dbus_connection_call_with_unix_fd_list_sync(bus, "org.openwave.Contacts", "/org/openwave/Contacts",
        "org.openwave.Contacts1", method, arguments, NULL, 0, 20000, sent, files, NULL, &error);
    if (!problem) { g_assert_no_error(error); return reply; }
    g_assert_null(reply);
    g_autofree char *name = g_dbus_error_get_remote_error(error), *wanted = g_strconcat("org.openwave.Contacts.", problem, NULL);
    g_assert_cmpstr(name, ==, wanted);
    g_clear_error(&error);
    return NULL;
}
static GVariant *ask(GDBusConnection *bus, const char *method, GVariant *arguments, const char *problem)
{ return ask_with(bus, method, arguments, -1, NULL, problem); }

static GVariant *fields(const char *text)
{
    GError *error = NULL;
    GVariant *value = g_variant_parse(G_VARIANT_TYPE("a{sv}"), text, NULL, NULL, &error);
    g_assert_no_error(error);
    return value;
}
static char *save(GDBusConnection *bus, const char *text)
{
    char *id;
    g_autoptr(GVariant) reply = ask(bus, "Save", g_variant_new("(@a{sv})", fields(text)), NULL);
    g_variant_get(reply, "(s)", &id);
    return id;
}
static char *change(GDBusConnection *bus, const char *id, const char *text)
{
    g_autofree char *all = g_strdup_printf("{'id': <'%s'>, %s", id, text + 1);
    return save(bus, all);
}
static void refuse(const char *text) { ask(own, "Save", g_variant_new("(@a{sv})", fields(text)), "InvalidRequest"); }

static GVariant *get(const char *id)
{
    g_autoptr(GVariant) reply = ask(own, "Get", g_variant_new("(s)", id), NULL);
    return g_variant_get_child_value(reply, 0);
}
/* The contact without its id, book and photo is this */
static void expect(const char *id, const char *text)
{
    g_autoptr(GVariant) contact = get(id);
    GVariantDict left;
    g_variant_dict_init(&left, contact);
    for (const char *const *name = (const char *const[]){"id", "book", "photo", NULL}; *name; ++name) g_variant_dict_remove(&left, *name);
    GVariantDict wanted;
    g_autoptr(GVariant) parsed = g_variant_ref_sink(fields(text));
    g_variant_dict_init(&wanted, parsed);
    GVariantIter iterator;
    const char *name;
    GVariant *value;
    g_variant_iter_init(&iterator, parsed);
    while (g_variant_iter_next(&iterator, "{&sv}", &name, &value)) {
        g_autoptr(GVariant) real = g_variant_dict_lookup_value(&left, name, NULL);
        g_autofree char *is = real ? g_variant_print(real, FALSE) : g_strdup("nothing"), *should = g_variant_print(value, FALSE);
        if (strcmp(is, should)) g_error("%s is %s instead of %s", name, is, should);
        g_variant_dict_remove(&left, name);
        g_variant_unref(value);
    }
    g_autoptr(GVariant) rest = g_variant_ref_sink(g_variant_dict_end(&left));
    g_autofree char *more = g_variant_print(rest, FALSE);
    g_assert_cmpstr(more, ==, "{}");
    g_variant_dict_clear(&wanted);
}
static guint count(void)
{
    g_autoptr(GVariant) reply = ask(own, "List", NULL, NULL), list = g_variant_get_child_value(reply, 0);
    return (guint)g_variant_n_children(list);
}
static void remove_all(void)
{
    g_autoptr(GVariant) reply = ask(own, "List", NULL, NULL), list = g_variant_get_child_value(reply, 0);
    GVariantBuilder ids;
    g_variant_builder_init(&ids, G_VARIANT_TYPE("as"));
    for (gsize i = 0; i < g_variant_n_children(list); ++i) {
        g_autoptr(GVariant) contact = g_variant_get_child_value(list, i);
        const char *id;
        g_assert_true(g_variant_lookup(contact, "id", "&s", &id));
        g_variant_builder_add(&ids, "s", id);
    }
    g_variant_unref(ask(own, "Remove", g_variant_new("(as)", &ids), NULL));
    g_assert_cmpuint(count(), ==, 0);
}
static int file_with(const void *bytes, gsize size)
{
    int file = memfd_create("test", MFD_CLOEXEC);
    g_assert_cmpint(write(file, bytes, size), ==, size);
    return file;
}
static char *content(GUnixFDList *files, gsize *size)
{
    int file = g_unix_fd_list_get(files, 0, NULL);
    struct stat status;
    g_assert_cmpint(fstat(file, &status), ==, 0);
    g_assert_cmpint(fcntl(file, F_GETFL) & O_ACCMODE, !=, O_WRONLY);
    char *bytes = g_malloc0((gsize)status.st_size + 1);
    g_assert_cmpint(pread(file, bytes, (gsize)status.st_size, 0), ==, status.st_size);
    /* The application can't change what the service has. */
    g_assert_cmpint(write(file, "x", 1), <, 0);
    close(file);
    if (size) *size = (gsize)status.st_size;
    return bytes;
}

static void access_is(GDBusConnection *bus, const char *wanted)
{
    g_autoptr(GVariant) reply = ask(bus, "GetAccess", NULL, NULL);
    const char *access;
    g_variant_get(reply, "(&s)", &access);
    g_assert_cmpstr(access, ==, wanted);
}

static void strangers(void)
{
    access_is(own, "write"); access_is(writer, "write"); access_is(reader, "read"); access_is(stranger, "none");
    g_autofree char *id = save(writer, "{'first': <'Ada'>, 'phones': <[('work', 'mobile', '+44 20 7946 0958')]>}");
    int file = file_with(picture, sizeof(picture));
    for (const char *const *method = (const char *const[]){"List", "ListBooks", NULL}; *method; ++method) {
        ask(stranger, *method, NULL, "NoAccess");
        g_variant_unref(ask(reader, *method, NULL, NULL));
        g_variant_unref(ask(writer, *method, NULL, NULL));
    }
    ask(stranger, "Get", g_variant_new("(s)", id), "NoAccess");
    ask(stranger, "GetPhoto", g_variant_new("(s)", id), "NoAccess");
    ask(stranger, "Match", g_variant_new("(^as)", (const char *[]){"112", NULL}), "NoAccess");
    ask(stranger, "Export", g_variant_new("(as)", NULL), "NoAccess");
    for (GDBusConnection **bus = (GDBusConnection *[]){stranger, reader, NULL}; *bus; ++bus) {
        ask(*bus, "Save", g_variant_new("(@a{sv})", fields("{'first': <'Eve'>}")), "NoAccess");
        ask(*bus, "Remove", g_variant_new("(^as)", (const char *[]){id, NULL}), "NoAccess");
        ask_with(*bus, "SetPhoto", g_variant_new("(sh)", id, 0), file, NULL, "NoAccess");
        ask(*bus, "RemovePhoto", g_variant_new("(s)", id), "NoAccess");
        ask_with(*bus, "Import", g_variant_new("(h)", 0), file, NULL, "NoAccess");
    }
    close(file);
    g_assert_cmpuint(count(), ==, 1);
    g_variant_unref(ask(writer, "Remove", g_variant_new("(^as)", (const char *[]){id, NULL}), NULL));
    g_assert_cmpuint(count(), ==, 0);
}

/* The shell may only ask who is calling. All connections of this process are the shell's as long as the file has its number. */
static void shell(void)
{
    const char *file = g_getenv("CONTACTS_SHELL"), *const number[] = {"+442079460958", NULL};
    g_autofree char *id = save(own, "{'first': <'Ada'>, 'phones': <[('work', 'mobile', '+44 20 7946 0958')]>}");
    int photo = file_with(picture, sizeof(picture));
    g_variant_unref(ask_with(own, "SetPhoto", g_variant_new("(sh)", id, 0), photo, NULL, NULL));
    ask(stranger, "Match", g_variant_new("(^as)", number), "NoAccess");
    g_autofree char *pid = g_strdup_printf("%d", getpid());
    g_assert_true(g_file_set_contents(file, pid, -1, NULL));
    g_autoptr(GVariant) reply = ask(stranger, "Match", g_variant_new("(^as)", number), NULL);
    const char *name;
    g_autoptr(GVariant) found = g_variant_get_child_value(reply, 0);
    g_variant_get_child(found, 0, "(&s&s&s)", NULL, &name, NULL);
    g_assert_cmpstr(name, ==, "Ada");
    g_autoptr(GUnixFDList) files = NULL;
    g_variant_unref(ask_with(stranger, "GetPhoto", g_variant_new("(s)", id), -1, &files, NULL));
    gsize size;
    g_autofree char *bytes = content(files, &size);
    g_assert_cmpmem(bytes, size, picture, sizeof(picture));
    access_is(stranger, "none");
    ask(stranger, "List", NULL, "NoAccess");
    ask(stranger, "ListBooks", NULL, "NoAccess");
    ask(stranger, "Get", g_variant_new("(s)", id), "NoAccess");
    ask(stranger, "Export", g_variant_new("(as)", NULL), "NoAccess");
    ask(stranger, "Save", g_variant_new("(@a{sv})", fields("{'first': <'Eve'>}")), "NoAccess");
    ask(stranger, "Remove", g_variant_new("(^as)", (const char *[]){id, NULL}), "NoAccess");
    ask(stranger, "RemovePhoto", g_variant_new("(s)", id), "NoAccess");
    ask_with(stranger, "SetPhoto", g_variant_new("(sh)", id, 0), photo, NULL, "NoAccess");
    ask_with(stranger, "Import", g_variant_new("(h)", 0), photo, NULL, "NoAccess");
    g_assert_true(g_file_set_contents(file, "1", -1, NULL));
    ask(stranger, "Match", g_variant_new("(^as)", number), "NoAccess");
    ask(stranger, "GetPhoto", g_variant_new("(s)", id), "NoAccess");
    close(photo);
    remove_all();
}

static void editing(void)
{
    g_autofree char *id = save(own, "{'prefix': <'Dr.'>, 'first': <' Şule '>, 'middle': <'N.'>, 'last': <'Öztürk'>, 'company': <'Jackson Ltd'>,"
        "'department': <'Weapons'>, 'position': <'Head of Management'>, 'nickname': <'Shu'>, 'note': <'Two\\nlines'>, 'birthday': <'1990-02-28'>,"
        "'favorite': <true>, 'phones': <[('work', '', '+1-332-184-1009'), ('home', 'mobile', '+81-90-1824-9912'), ('', 'fax', ' ')]>,"
        "'emails': <[('work', 'a@example.org'), ('home', 'b@example.org')]>, 'websites': <[('', 'https://example.org')]>,"
        "'addresses': <[('home', 'Long Street 1', '34000', 'İstanbul', '', 'Türkiye')]>}");
    const char *all = "{'name': <'Şule N. Öztürk'>, 'prefix': <'Dr.'>, 'first': <'Şule'>, 'middle': <'N.'>, 'last': <'Öztürk'>, 'company': <'Jackson Ltd'>,"
        "'department': <'Weapons'>, 'position': <'Head of Management'>, 'nickname': <'Shu'>, 'note': <'Two\\nlines'>, 'birthday': <'1990-02-28'>,"
        "'favorite': <true>, 'phones': <[('work', '', '+1-332-184-1009'), ('home', 'mobile', '+81-90-1824-9912')]>,"
        "'emails': <[('work', 'a@example.org'), ('home', 'b@example.org')]>, 'websites': <[('', 'https://example.org')]>,"
        "'addresses': <[('home', 'Long Street 1', '34000', 'İstanbul', '', 'Türkiye')]>}";
    expect(id, all);
    /* Saving what is there changes nothing. */
    g_free(change(own, id, "{'first': <'Şule'>, 'phones': <[('work', '', '+1-332-184-1009'), ('home', 'mobile', '+81-90-1824-9912')]>}"));
    expect(id, all);
    /* Only the named fields change, and lists keep their order. */
    g_autofree char *same = change(own, id, "{'first': <'Sule'>, 'middle': <''>, 'note': <''>, 'birthday': <''>, 'favorite': <false>, 'nickname': <''>,"
        "'department': <''>, 'phones': <[('other', 'pager', '555 0100'), ('home', 'mobile', '+81-90-1824-9912')]>, 'emails': <@a(ss) []>,"
        "'addresses': <@a(ssssss) []>}");
    g_assert_cmpstr(same, ==, id);
    expect(id, "{'name': <'Sule Öztürk'>, 'prefix': <'Dr.'>, 'first': <'Sule'>, 'last': <'Öztürk'>, 'company': <'Jackson Ltd'>,"
        "'position': <'Head of Management'>, 'favorite': <false>, 'phones': <[('other', 'pager', '555 0100'), ('home', 'mobile', '+81-90-1824-9912')]>,"
        "'websites': <[('', 'https://example.org')]>}");
    /* The same number twice, in another order */
    g_free(change(own, id, "{'phones': <[('home', '', '+81-90-1824-9912'), ('work', '', '555 0100'), ('home', 'fax', '555 0100')]>, 'websites': <@a(ss) []>}"));
    expect(id, "{'name': <'Sule Öztürk'>, 'prefix': <'Dr.'>, 'first': <'Sule'>, 'last': <'Öztürk'>, 'company': <'Jackson Ltd'>,"
        "'position': <'Head of Management'>, 'favorite': <false>, 'phones': <[('home', '', '+81-90-1824-9912'), ('work', '', '555 0100'), ('home', 'fax', '555 0100')]>}");
    /* One in the middle, and without the first one */
    g_autofree char *three = save(own, "{'first': <'A'>, 'phones': <[('work', '', '1001'), ('home', 'mobile', '1002'), ('other', 'fax', '1003')]>}");
    g_free(change(own, three, "{'phones': <[('work', '', '1001'), ('home', '', '1009'), ('home', 'mobile', '1002'), ('other', 'fax', '1003')]>}"));
    expect(three, "{'name': <'A'>, 'first': <'A'>, 'favorite': <false>, 'phones': <[('work', '', '1001'), ('home', '', '1009'), ('home', 'mobile', '1002'), ('other', 'fax', '1003')]>}");
    g_free(change(own, three, "{'phones': <[('other', 'fax', '1003'), ('home', 'mobile', '1002'), ('home', '', '1009')]>}"));
    expect(three, "{'name': <'A'>, 'first': <'A'>, 'favorite': <false>, 'phones': <[('other', 'fax', '1003'), ('home', 'mobile', '1002'), ('home', '', '1009')]>}");
    g_variant_unref(ask(own, "Remove", g_variant_new("(^as)", (const char *[]){three, NULL}), NULL));
    /* Names of contacts without one */
    g_free(change(own, id, "{'first': <''>, 'last': <''>}"));
    expect(id, "{'name': <'Jackson Ltd'>, 'prefix': <'Dr.'>, 'company': <'Jackson Ltd'>, 'position': <'Head of Management'>, 'favorite': <false>,"
        "'phones': <[('home', '', '+81-90-1824-9912'), ('work', '', '555 0100'), ('home', 'fax', '555 0100')]>}");
    g_free(change(own, id, "{'company': <''>, 'position': <''>, 'prefix': <''>}"));
    expect(id, "{'name': <'+81-90-1824-9912'>, 'favorite': <false>, 'phones': <[('home', '', '+81-90-1824-9912'), ('work', '', '555 0100'), ('home', 'fax', '555 0100')]>}");
    g_autofree char *other = save(own, "{'emails': <[('', 'only@example.org')]>}");
    g_autoptr(GVariant) reply = ask(reader, "List", NULL, NULL);
    g_autofree char *list = g_variant_print(reply, FALSE);
    g_assert_nonnull(strstr(list, "'name': <'only@example.org'>"));
    g_assert_nonnull(strstr(list, "'numbers': <['+81-90-1824-9912', '555 0100', '555 0100']>"));
    g_assert_cmpuint(count(), ==, 2);

    refuse("{}"); refuse("{'first': <'  '>}"); refuse("{'prefix': <'Dr.'>}"); refuse("{'first': <5>}"); refuse("{'shoe': <'42'>, 'first': <'A'>}");
    refuse("{'first': <'A'>, 'birthday': <'yesterday'>}"); refuse("{'first': <'A'>, 'phones': <[('moon', '', '1')]>}");
    refuse("{'first': <'A'>, 'phones': <[('home', 'smoke', '1')]>}"); refuse("{'first': <'A'>, 'phones': <['1']>}"); refuse("{'first': <'A'>, 'favorite': <'yes'>}");
    g_autofree char *long_name = g_strnfill(1001, 'x'), *long_text = g_strdup_printf("{'first': <'%s'>}", long_name);
    refuse(long_text);
    g_assert_cmpuint(count(), ==, 2);
    for (const char *const *wrong = (const char *const[]){"", "sql-", "sql-0", "sql-99999", "sql-1x", "../1", "sql--1", "sql-99999999999999999999", NULL}; *wrong; ++wrong) {
        ask(own, "Get", g_variant_new("(s)", *wrong), "NoContact");
        ask(own, "Remove", g_variant_new("(^as)", (const char *[]){*wrong, NULL}), "NoContact");
        if (**wrong) ask(own, "Save", g_variant_new("(@a{sv})", g_variant_new_parsed("{'id': <%s>, 'first': <'A'>}", *wrong)), "NoContact");
    }
    /* Either all of them or none */
    ask(own, "Remove", g_variant_new("(^as)", (const char *[]){id, "sql-99999", NULL}), "NoContact");
    g_assert_cmpuint(count(), ==, 2);
    g_variant_unref(ask(own, "Remove", g_variant_new("(^as)", (const char *[]){id, other, id, NULL}), NULL));
    ask(own, "Get", g_variant_new("(s)", id), "NoContact");
    g_assert_cmpuint(count(), ==, 0);
}

static char *photo_of(const char *id)
{
    g_autoptr(GVariant) contact = get(id);
    char *photo = NULL;
    g_variant_lookup(contact, "photo", "s", &photo);
    return photo;
}

static void photos(void)
{
    g_autofree char *id = save(own, "{'first': <'Ada'>}");
    g_assert_null(photo_of(id));
    ask(own, "GetPhoto", g_variant_new("(s)", id), "NoPhoto");
    int first = file_with(picture, sizeof(picture)), second = file_with(other_picture, sizeof(other_picture)), text = file_with("hello", 5);
    g_variant_unref(ask_with(own, "SetPhoto", g_variant_new("(sh)", id, 0), first, NULL, NULL));
    g_autofree char *one = photo_of(id);
    g_assert_nonnull(one);
    g_autoptr(GUnixFDList) files = NULL;
    g_variant_unref(ask_with(reader, "GetPhoto", g_variant_new("(s)", id), -1, &files, NULL));
    /* It's a copy in memory that nobody can change. SELinux keeps the service's own files from everybody else. */
    g_assert_cmpint(fcntl(g_unix_fd_list_peek_fds(files, NULL)[0], F_GET_SEALS), ==, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL);
    gsize size;
    g_autofree char *bytes = content(files, &size);
    g_assert_cmpmem(bytes, size, picture, sizeof(picture));
    /* Another photo has another name, which tells applications that it's new. */
    g_variant_unref(ask_with(own, "SetPhoto", g_variant_new("(sh)", id, 0), second, NULL, NULL));
    g_autofree char *two = photo_of(id);
    g_assert_cmpstr(one, !=, two);
    g_free(change(own, id, "{'last': <'Lovelace'>}"));
    g_autofree char *still = photo_of(id);
    g_assert_cmpstr(two, ==, still);
    ask_with(own, "SetPhoto", g_variant_new("(sh)", id, 0), text, NULL, "InvalidRequest");
    ask_with(own, "SetPhoto", g_variant_new("(sh)", "sql-999", 0), first, NULL, "NoContact");
    /* A pipe would keep the service waiting, and so would a folder or a file that can't be read. */
    int ends[2], folder = open("/tmp", O_RDONLY | O_DIRECTORY), closed = open("/proc/self/fd", O_PATH);
    g_assert_cmpint(pipe(ends), ==, 0);
    ask_with(own, "SetPhoto", g_variant_new("(sh)", id, 0), ends[0], NULL, "InvalidRequest");
    ask_with(own, "SetPhoto", g_variant_new("(sh)", id, 0), folder, NULL, "InvalidRequest");
    ask_with(own, "SetPhoto", g_variant_new("(sh)", id, 0), closed, NULL, "InvalidRequest");
    ask_with(own, "SetPhoto", g_variant_new("(sh)", id, 3), first, NULL, "InvalidRequest");
    int large = memfd_create("large", MFD_CLOEXEC);
    g_assert_cmpint(ftruncate(large, 5 * 1024 * 1024), ==, 0);
    ask_with(own, "SetPhoto", g_variant_new("(sh)", id, 0), large, NULL, "InvalidRequest");
    g_autofree char *kept = photo_of(id);
    g_assert_cmpstr(two, ==, kept);
    g_variant_unref(ask(own, "RemovePhoto", g_variant_new("(s)", id), NULL));
    g_assert_null(photo_of(id));
    g_variant_unref(ask(own, "RemovePhoto", g_variant_new("(s)", id), NULL));
    g_variant_unref(ask_with(own, "SetPhoto", g_variant_new("(sh)", id, 0), first, NULL, NULL));
    remove_all();
}

static void numbers(void)
{
    g_free(save(own, "{'first': <'London'>, 'phones': <[('', '', '+44 20 7946 0958')]>}"));
    g_free(save(own, "{'first': <'Istanbul'>, 'phones': <[('', '', '0532 184 10 09'), ('', '', '444 0 444')]>}"));
    g_free(save(own, "{'first': <'Emergency'>, 'phones': <[('', '', '112')]>}"));
    g_autoptr(GVariant) reply = ask(reader, "Match", g_variant_new("(^as)", (const char *[]){"02079460958", "+442079460958", "0044 (20) 7946-0958",
        "+90 532 184 10 09", "5321841009", "1841009", "4440444", "112", "0112", "1112", "+1 212 184 1009", "", "hello", NULL}), NULL);
    g_autoptr(GVariant) found = g_variant_get_child_value(reply, 0);
    const char *const wanted[] = {"London", "London", "London", "Istanbul", "Istanbul", "Istanbul", "Istanbul", "Emergency", "", "", "", "", ""};
    g_assert_cmpuint(g_variant_n_children(found), ==, G_N_ELEMENTS(wanted));
    for (gsize i = 0; i < G_N_ELEMENTS(wanted); ++i) {
        const char *id, *name, *photo;
        g_variant_get_child(found, i, "(&s&s&s)", &id, &name, &photo);
        if (strcmp(name, wanted[i])) g_error("number %zu is \"%s\" instead of \"%s\"", i, name, wanted[i]);
        g_assert_cmpint(!*id, ==, !*name);
    }
    remove_all();
    g_autoptr(GVariant) nobody = ask(reader, "Match", g_variant_new("(^as)", (const char *[]){"112", NULL}), NULL);
    g_autofree char *text = g_variant_print(nobody, FALSE);
    g_assert_cmpstr(text, ==, "([('', '', '')],)");
}

static void import(const char *text, guint added, guint known)
{
    int file = file_with(text, strlen(text));
    guint new_ones, old_ones;
    g_autoptr(GVariant) reply = ask_with(own, "Import", g_variant_new("(h)", 0), file, NULL, NULL);
    g_variant_get(reply, "(uu)", &new_ones, &old_ones);
    g_assert_cmpuint(new_ones, ==, added);
    g_assert_cmpuint(old_ones, ==, known);
    close(file);
}
static char *called(const char *name)
{
    g_autoptr(GVariant) reply = ask(own, "List", NULL, NULL), list = g_variant_get_child_value(reply, 0);
    for (gsize i = 0; i < g_variant_n_children(list); ++i) {
        g_autoptr(GVariant) contact = g_variant_get_child_value(list, i);
        const char *is;
        char *id;
        if (g_variant_lookup(contact, "name", "&s", &is) && !strcmp(is, name) && g_variant_lookup(contact, "id", "s", &id)) return id;
    }
    g_error("nobody is called %s", name);
}

static void cards(void)
{
    g_autofree char *image = g_base64_encode((const guchar *)picture, sizeof(picture));
    g_autofree char *text = g_strdup_printf(
        "BEGIN:VCARD\r\nVERSION:3.0\r\nN:Öztürk;Şule;;Dr.;\r\nFN:Dr. Şule Öztürk\r\nUID:one\r\nTEL;TYPE=CELL,HOME:+90 532 184 10 09\r\nTEL;TYPE=WORK:0212 555 01 00\r\n"
        "EMAIL;TYPE=WORK:sule@example.org\r\nORG:Jackson Ltd;Weapons\r\nTITLE:Head\r\nBDAY:1990-02-28\r\nPHOTO;ENCODING=b;TYPE=PNG:%s\r\nEND:VCARD\r\n"
        "BEGIN:VCARD\r\nVERSION:3.0\r\nN:;;;;\r\nFN:Only A Label\r\nUID:one\r\nTEL:112\r\nEND:VCARD\r\n"
        "BEGIN:VCARD\r\nVERSION:3.0\r\nN:;;;;\r\nFN:Some Company\r\nORG:Some Company\r\nPHOTO;VALUE=URI:file:///etc/passwd\r\nEND:VCARD\r\n"
        "BEGIN:VCARD\r\nVERSION:2.1\r\nN;CHARSET=UTF-8;ENCODING=QUOTED-PRINTABLE:K=C3=B6=C3=A7;Muhammed\r\nTEL;CELL:555 0101\r\nEND:VCARD\r\n"
        "BEGIN:VCARD\r\nVERSION:3.0\r\nN:;;;;\r\nEND:VCARD\r\n", image);
    import(text, 4, 0);
    g_autofree char *sule = called("Şule Öztürk");
    expect(sule, "{'name': <'Şule Öztürk'>, 'prefix': <'Dr.'>, 'first': <'Şule'>, 'last': <'Öztürk'>, 'company': <'Jackson Ltd'>, 'department': <'Weapons'>,"
        "'position': <'Head'>, 'birthday': <'1990-02-28'>, 'favorite': <false>, 'phones': <[('home', 'mobile', '+90 532 184 10 09'), ('work', '', '0212 555 01 00')]>,"
        "'emails': <[('work', 'sule@example.org')]>}");
    g_autoptr(GUnixFDList) files = NULL;
    g_variant_unref(ask_with(own, "GetPhoto", g_variant_new("(s)", sule), -1, &files, NULL));
    gsize size;
    g_autofree char *photo = content(files, &size);
    g_assert_cmpmem(photo, size, picture, sizeof(picture));
    g_autofree char *label = called("Only A Label"), *company = called("Some Company"), *old = called("Muhammed Köç");
    /* A card can't bring a file of the system. */
    ask(own, "GetPhoto", g_variant_new("(s)", company), "NoPhoto");
    expect(company, "{'name': <'Some Company'>, 'company': <'Some Company'>, 'favorite': <false>}");
    /* The second time, they are all there already. */
    import(text, 0, 4);
    g_assert_cmpuint(count(), ==, 4);
    /* Out and in again */
    g_clear_object(&files);
    g_variant_unref(ask_with(reader, "Export", g_variant_new("(as)", NULL), -1, &files, NULL));
    g_autofree char *written = content(files, NULL);
    g_assert_nonnull(strstr(written, "FN:Only A Label"));
    remove_all();
    import(written, 4, 0);
    g_autofree char *again = called("Şule Öztürk");
    g_clear_object(&files);
    g_variant_unref(ask_with(own, "GetPhoto", g_variant_new("(s)", again), -1, &files, NULL));
    g_autofree char *copy = content(files, &size);
    g_assert_cmpmem(copy, size, picture, sizeof(picture));
    /* One of them */
    g_clear_object(&files);
    g_variant_unref(ask_with(own, "Export", g_variant_new("(^as)", (const char *[]){again, NULL}), -1, &files, NULL));
    g_autofree char *single = content(files, NULL);
    g_assert_null(strstr(single, "Only A Label"));
    ask(own, "Export", g_variant_new("(^as)", (const char *[]){"sql-9999", NULL}), "NoContact");
    for (const char *const *wrong = (const char *const[]){"", "hello", "BEGIN:VCARD\r\nVERSION:3.0\r\nFN:No End\r\n", "BEGIN:VCALENDAR\r\nEND:VCALENDAR\r\n", NULL}; *wrong; ++wrong) {
        int file = file_with(*wrong, strlen(*wrong));
        GError *error = NULL;
        g_autoptr(GUnixFDList) sent = g_unix_fd_list_new_from_array(&file, 1);
        g_autoptr(GVariant) reply = g_dbus_connection_call_with_unix_fd_list_sync(own, "org.openwave.Contacts", "/org/openwave/Contacts",
            "org.openwave.Contacts1", "Import", g_variant_new("(h)", 0), NULL, 0, 20000, sent, NULL, NULL, &error);
        guint added = 0;
        if (reply) g_variant_get(reply, "(uu)", &added, NULL);
        g_assert_cmpuint(added, ==, 0);
        g_clear_error(&error);
    }
    g_assert_cmpuint(count(), ==, 4);
    remove_all();
}

static void heard(GDBusConnection *bus, const char *sender, const char *path, const char *interface, const char *name, GVariant *values, gpointer data)
{
    (void)bus; (void)sender; (void)path; (void)interface; (void)name;
    /* Nothing about what has changed */
    g_assert_cmpuint(g_variant_n_children(values), ==, 0);
    ++*(guint *)data;
}

static void many(void)
{
    guint signals = 0;
    g_dbus_connection_signal_subscribe(stranger, NULL, "org.openwave.Contacts1", "Changed", "/org/openwave/Contacts", NULL, 0, heard, &signals, NULL);
    GString *text = g_string_new(NULL);
    for (guint i = 0; i < 1000; ++i)
        g_string_append_printf(text, "BEGIN:VCARD\r\nVERSION:3.0\r\nN:Last%u;First%u;;;\r\nTEL;TYPE=CELL:+90 532 %07u\r\nEMAIL:first%u@example.org\r\nEND:VCARD\r\n", i, i, i * 7919, i);
    gint64 start = g_get_monotonic_time();
    import(text->str, 1000, 0);
    const gint64 imported = g_get_monotonic_time();
    g_assert_cmpuint(count(), ==, 1000);
    const gint64 listed = g_get_monotonic_time();
    g_assert_cmpuint(count(), ==, 1000);
    const gint64 again = g_get_monotonic_time();
    GPtrArray *wanted = g_ptr_array_new_with_free_func(g_free);
    for (guint i = 0; i < 500; ++i) g_ptr_array_add(wanted, g_strdup_printf("0532 %07u", i * 7919));
    g_ptr_array_add(wanted, NULL);
    g_autoptr(GVariant) reply = ask(reader, "Match", g_variant_new("(^as)", wanted->pdata), NULL), found = g_variant_get_child_value(reply, 0);
    const gint64 matched = g_get_monotonic_time();
    const char *name;
    g_variant_get_child(found, 499, "(&s&s&s)", NULL, &name, NULL);
    g_assert_cmpstr(name, ==, "First499 Last499");
    g_printerr("1000 contacts: import %ld ms, first list %ld ms, next list %ld ms, 500 numbers %ld ms\n", (long)((imported - start) / 1000),
               (long)((listed - imported) / 1000), (long)((again - listed) / 1000), (long)((matched - again) / 1000));
    remove_all();
    while (g_main_context_iteration(NULL, FALSE)) continue;
    g_assert_cmpuint(signals, ==, 2);
    g_string_free(text, TRUE);
}

/* These are for what the service keeps in its files. */
static void leave(void)
{
    g_autofree char *id = save(own, "{'first': <'Still'>, 'last': <'Here'>, 'phones': <[('home', 'mobile', '555 0102')]>}");
    int file = file_with(picture, sizeof(picture));
    g_variant_unref(ask_with(own, "SetPhoto", g_variant_new("(sh)", id, 0), file, NULL, NULL));
}
/* Another number for a while, which is then gone */
static void change_number(void)
{
    g_autofree char *id = called("Still Here");
    g_free(change(own, id, "{'phones': <[('home', 'mobile', '555 0199')]>, 'note': <'555 0199'>}"));
    g_free(change(own, id, "{'phones': <[('home', 'mobile', '555 0102')]>, 'note': <''>}"));
}
static void find(void)
{
    g_autofree char *id = called("Still Here");
    expect(id, "{'name': <'Still Here'>, 'first': <'Still'>, 'last': <'Here'>, 'favorite': <false>, 'phones': <[('home', 'mobile', '555 0102')]>}");
    g_autofree char *photo = photo_of(id);
    g_assert_nonnull(photo);
    remove_all();
}

int main(int words, char **word)
{
    g_assert_cmpint(words, >, 1);
    const gboolean only_serve = !strcmp(word[1], "serve");
    if (!only_serve) { own = join(&own_name); writer = join(&writer_name); reader = join(&reader_name); stranger = join(NULL); }
    GAsyncQueue *ready = g_async_queue_new();
    GThread *thread = g_thread_new("services", serve, ready);
    g_async_queue_pop(ready);
    if (only_serve) { g_thread_join(thread); return 0; }
    static const struct { const char *name; void (*run)(void); } tests[] = {{"strangers", strangers}, {"shell", shell}, {"editing", editing}, {"photos", photos},
        {"numbers", numbers}, {"cards", cards}, {"many", many}, {"leave", leave}, {"change", change_number}, {"find", find}};
    for (gsize i = 0; i < G_N_ELEMENTS(tests); ++i) if (!strcmp(tests[i].name, word[1])) { tests[i].run(); return 0; }
    return 2;
}
