#include "store.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QLocale>
#include <OpenWave/OpenWaveIdentity.h>
#include <OpenWave/OpenWaveXml.h>
#include <gio/gunixfdlist.h>
#include <glib-unix.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>

namespace {
constexpr auto BusName = "org.openwave.Contacts", ObjectPath = "/org/openwave/Contacts", Interface = "org.openwave.Contacts1";
constexpr auto OwnApplication = "com.openwave.contacts";
#ifndef CONTACTS_TESTING
constexpr auto Folder = "/Data/System/Services/com.openwave.contactsd";
#endif
constexpr gsize MostPhoto = 4 * 1024 * 1024, MostCards = 64 * 1024 * 1024;
constexpr int MostNumbers = 2000;

enum Access { None, Read, Write };

struct Service {
    GDBusConnection *bus;
    Store *store;
    int result;
};

char *supervised(Service *service, const char *name, const char *pidfile)
{
#ifdef CONTACTS_TESTING
    Q_UNUSED(service) Q_UNUSED(pidfile)
    return g_strdup(name);
#else
    return openwave_service_owner(service->bus, name, pidfile, nullptr);
#endif
}

GVariant *ask(Service *service, const char *name, const char *pidfile, const char *path, const char *interface, const char *method,
              GVariant *arguments, const char *type)
{
    g_variant_ref_sink(arguments);
    g_autofree char *owner = supervised(service, name, pidfile);
    GVariant *reply = owner ? g_dbus_connection_call_sync(service->bus, owner, path, interface, method, arguments, G_VARIANT_TYPE(type),
        G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, nullptr) : nullptr;
    g_variant_unref(arguments);
    return reply;
}

bool allowed(Service *service, const char *sender, const char *permission)
{
    g_autofree char *correlation = g_uuid_string_random();
    g_autoptr(GVariant) reply = ask(service, "org.openwave.Permissions", "/run/openwave/permissiond.pid", "/org/openwave/Permissions",
        "org.openwave.Permissions1", "QueryFor", g_variant_new("(sss)", sender, permission, correlation), "(ss)");
    if (!reply) return false;
    const char *same, *state;
    g_variant_get(reply, "(&s&s)", &same, &state);
    return !qstrcmp(same, correlation) && !qstrcmp(state, "granted");
}

// The Contacts application may do everything. The others need the user's permission.
Access access(Service *service, const char *sender, Access wanted)
{
    g_autoptr(GVariant) reply = ask(service, "org.openwave.Applications", "/run/openwave/appd.pid", "/org/openwave/Applications",
        "org.openwave.Applications1", "ResolveCaller", g_variant_new("(s)", sender), "(a{sv})");
    if (reply) {
        g_autoptr(GVariant) identity = g_variant_get_child_value(reply, 0);
        const char *application = nullptr;
        if (g_variant_lookup(identity, "appId", "&s", &application) && !qstrcmp(application, OwnApplication)) return Write;
    }
    // Whoever may change the contacts may also see them.
    if (allowed(service, sender, "contacts.write")) return Write;
    return wanted < Write && allowed(service, sender, "contacts.read") ? Read : None;
}

// The phone's shell, which shows who is calling
bool isShell(Service *service, const char *sender)
{
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(service->bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
        "GetConnectionCredentials", g_variant_new("(s)", sender), G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, nullptr);
    if (!reply) return false;
    g_autoptr(GVariant) fields = g_variant_get_child_value(reply, 0);
    guint uid, pid;
    if (!g_variant_lookup(fields, "UnixUserID", "u", &uid) || !g_variant_lookup(fields, "ProcessID", "u", &pid)) return false;
#ifdef CONTACTS_TESTING
    QFile shell(qEnvironmentVariable("CONTACTS_SHELL"));
    return shell.open(QIODevice::ReadOnly) && shell.readAll().toUInt() == pid;
#else
    return openwave_current_shell(uid, pid);
#endif
}

void fail(GDBusMethodInvocation *call, const Problem &problem)
{
    const QByteArray name = QByteArray(BusName) + '.' + problem.kind;
    g_dbus_method_invocation_return_dbus_error(call, name.constData(), problem.text.toUtf8().constData());
}

// A file that the application has sent. Anything else, such as a pipe, could keep the service waiting.
QByteArray received(GDBusMethodInvocation *call, gint32 index, gsize most)
{
    GUnixFDList *files = g_dbus_message_get_unix_fd_list(g_dbus_method_invocation_get_message(call));
    const int file = files && index >= 0 && index < g_unix_fd_list_get_length(files) ? g_unix_fd_list_get(files, index, nullptr) : -1;
    struct stat about;
    const int flags = file >= 0 ? fcntl(file, F_GETFL) : -1;
    const bool okay = flags >= 0 && (flags & O_ACCMODE) != O_WRONLY && !(flags & O_PATH) && !fstat(file, &about) && S_ISREG(about.st_mode);
    QByteArray bytes;
    if (okay && gsize(about.st_size) <= most) {
        bytes.resize(about.st_size);
        qsizetype done = 0;
        ssize_t count;
        while (done < bytes.size() && (count = pread(file, bytes.data() + done, bytes.size() - done, done)) > 0) done += count;
        bytes.truncate(done);
    }
    if (file >= 0) close(file);
    if (!okay) throw Problem{"InvalidRequest", QStringLiteral("This isn't a file that can be read")};
    if (gsize(about.st_size) > most) throw Problem{"InvalidRequest", QStringLiteral("The file is too large")};
    return bytes;
}

// Hands a descriptor over and closes it here
void answerWithFile(GDBusMethodInvocation *call, int file)
{
    g_autoptr(GUnixFDList) files = g_unix_fd_list_new();
    const int index = g_unix_fd_list_append(files, file, nullptr);
    close(file);
    if (index < 0) throw Problem{"Failed", QStringLiteral("There are too many open files")};
    g_dbus_method_invocation_return_value_with_unix_fd_list(call, g_variant_new("(h)", index), files);
}

int sealed(const QByteArray &bytes)
{
    const int file = memfd_create("contacts", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    qsizetype done = 0;
    ssize_t count = 0;
    while (file >= 0 && done < bytes.size() && (count = write(file, bytes.constData() + done, bytes.size() - done)) > 0) done += count;
    if (file < 0 || done < bytes.size() || lseek(file, 0, SEEK_SET) < 0
        || fcntl(file, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL)) {
        if (file >= 0) close(file);
        throw Problem{"Failed", QStringLiteral("There isn't enough memory")};
    }
    return file;
}

QStringList strings(GVariant *arguments)
{
    g_autoptr(GVariant) list = g_variant_get_child_value(arguments, 0);
    QStringList result;
    GVariantIter iterator;
    const char *text;
    g_variant_iter_init(&iterator, list);
    while (g_variant_iter_next(&iterator, "&s", &text)) result.append(QString::fromUtf8(text));
    return result;
}

struct Method {
    const char *name;
    Access access;
    void (*run)(Service *, GDBusMethodInvocation *, GVariant *, const QString &id);
    // Whether the shell may do it without a permission
    bool shell = false;
};

void answer(GDBusMethodInvocation *call, GVariant *value = nullptr) { g_dbus_method_invocation_return_value(call, value); }

// Says that something is different, but not what: everybody can hear it.
void tell(Service *service)
{
    g_dbus_connection_emit_signal(service->bus, nullptr, ObjectPath, Interface, "Changed", nullptr, nullptr);
}

const Method methods[] = {
    {"List", Read, [](Service *service, GDBusMethodInvocation *call, GVariant *, const QString &) {
        answer(call, g_variant_new("(@aa{sv})", service->store->list()));
    }},
    {"Get", Read, [](Service *service, GDBusMethodInvocation *call, GVariant *, const QString &id) {
        answer(call, g_variant_new("(@a{sv})", service->store->contact(id)));
    }},
    {"Save", Write, [](Service *service, GDBusMethodInvocation *call, GVariant *arguments, const QString &) {
        g_autoptr(GVariant) fields = g_variant_get_child_value(arguments, 0);
        const QString saved = service->store->save(fields);
        answer(call, g_variant_new("(s)", saved.toUtf8().constData()));
        tell(service);
    }},
    {"Remove", Write, [](Service *service, GDBusMethodInvocation *call, GVariant *arguments, const QString &) {
        service->store->remove(strings(arguments));
        answer(call);
        tell(service);
    }},
    {"GetPhoto", Read, [](Service *service, GDBusMethodInvocation *call, GVariant *, const QString &id) {
        answerWithFile(call, sealed(service->store->photo(id)));
    }, true},
    {"SetPhoto", Write, [](Service *service, GDBusMethodInvocation *call, GVariant *arguments, const QString &id) {
        gint32 index;
        g_variant_get_child(arguments, 1, "h", &index);
        service->store->setPhoto(id, received(call, index, MostPhoto));
        answer(call);
        tell(service);
    }},
    {"RemovePhoto", Write, [](Service *service, GDBusMethodInvocation *call, GVariant *, const QString &id) {
        service->store->removePhoto(id);
        answer(call);
        tell(service);
    }},
    {"Match", Read, [](Service *service, GDBusMethodInvocation *call, GVariant *arguments, const QString &) {
        const QStringList numbers = strings(arguments);
        if (numbers.size() > MostNumbers) throw Problem{"InvalidRequest", QStringLiteral("There are too many numbers")};
        answer(call, g_variant_new("(@a(sss))", service->store->match(numbers)));
    }, true},
    {"ListBooks", Read, [](Service *service, GDBusMethodInvocation *call, GVariant *, const QString &) {
        answer(call, g_variant_new("(@a(ss))", service->store->books()));
    }},
    {"Import", Write, [](Service *service, GDBusMethodInvocation *call, GVariant *arguments, const QString &) {
        gint32 index;
        guint added = 0, known = 0;
        g_variant_get(arguments, "(h)", &index);
        service->store->addCards(received(call, index, MostCards), &added, &known);
        answer(call, g_variant_new("(uu)", added, known));
        if (added) tell(service);
    }},
    {"Export", Read, [](Service *service, GDBusMethodInvocation *call, GVariant *arguments, const QString &) {
        answerWithFile(call, sealed(service->store->cards(strings(arguments))));
    }},
};

void called(GDBusConnection *, const char *sender, const char *, const char *, const char *name, GVariant *arguments,
            GDBusMethodInvocation *call, gpointer data)
{
    auto *service = static_cast<Service *>(data);
    if (!qstrcmp(name, "GetAccess")) {
        constexpr const char *names[] = {"none", "read", "write"};
        answer(call, g_variant_new("(s)", names[access(service, sender, Read)]));
        return;
    }
    const Method *method = std::find_if(std::begin(methods), std::end(methods), [&](const Method &one) { return !qstrcmp(one.name, name); });
    try {
        if (!(method->shell && isShell(service, sender)) && access(service, sender, method->access) < method->access)
            throw Problem{"NoAccess", method->access == Write ? QStringLiteral("This application may not change the contacts")
                                                              : QStringLiteral("This application may not see the contacts")};
        // The first argument of these is one contact.
        QString id;
        if (g_variant_n_children(arguments) > 0) {
            g_autoptr(GVariant) first = g_variant_get_child_value(arguments, 0);
            if (g_variant_is_of_type(first, G_VARIANT_TYPE_STRING)) id = QString::fromUtf8(g_variant_get_string(first, nullptr));
        }
        method->run(service, call, arguments, id);
    } catch (const Problem &problem) {
        // What the application has asked for stays out of the log.
        if (!qstrcmp(problem.kind, "Failed")) g_warning("contactsd: %s: %s", name, problem.text.toUtf8().constData());
        fail(call, problem);
    }
}

void nameLost(GDBusConnection *, const char *name, gpointer data)
{
    g_warning("contactsd: %s belongs to somebody else, or the bus is gone", name);
    static_cast<Service *>(data)->result = 1;
    QCoreApplication::exit(1);
}
}

int main(int count, char **words)
{
#ifdef CONTACTS_TESTING
    const QString folder = qEnvironmentVariable("CONTACTS_FOLDER");
#else
    const QString folder = QString::fromLatin1(Folder);
#endif
    // Everything that the database needs is in the service's own folder, where no application gets in.
    qputenv("XDG_DATA_HOME", folder.toUtf8());
    qunsetenv("QTCONTACTS_SQLITE_PLUGIN_PATH");
    umask(0077);
    // Applications sort the contacts for themselves. The database would need ICU to do it in the user's language.
    QLocale::setDefault(QLocale::c());
    QCoreApplication application(count, words);

    GError *error = nullptr;
    Service service{};
    std::unique_ptr<Store> store;
    try {
        store = std::make_unique<Store>(folder);
    } catch (const Problem &problem) {
        g_warning("contactsd: %s", problem.text.toUtf8().constData());
        return 1;
    }
    service.store = store.get();
    service.bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &error);
    GDBusNodeInfo *node = service.bus ? openwave_xml_load_dbus_interface(Interface, &error) : nullptr;
    static const GDBusInterfaceVTable table = {called, nullptr, nullptr, {}};
    if (!node || !g_dbus_connection_register_object(service.bus, ObjectPath, node->interfaces[0], &table, &service, nullptr, &error)) {
        g_warning("contactsd: %s", error ? error->message : "no interface");
        return 1;
    }
    const auto stop = [](gpointer) -> gboolean { QCoreApplication::quit(); return G_SOURCE_REMOVE; };
    g_unix_signal_add(SIGTERM, stop, nullptr);
    g_unix_signal_add(SIGINT, stop, nullptr);
    const guint name = g_bus_own_name_on_connection(service.bus, BusName, G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE, nullptr, nameLost, &service, nullptr);
    application.exec();
    g_bus_unown_name(name);
    g_dbus_node_info_unref(node);
    g_dbus_connection_flush_sync(service.bus, nullptr, nullptr);
    return service.result;
}
