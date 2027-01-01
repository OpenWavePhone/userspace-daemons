/* modem.c: a modem for the test, shown on the system bus like HALF (half) or ModemManager (manager) does it
     modem half|manager [KEY=VALUE...]
   It says "ready" and then reads lines. "KEY=VALUE..." with tabs in between changes the modem, which answers "ok". "calls" answers
   with what the modem was asked to do. numbers can have several values with | in between, and link is a list of words. */
#include <gio/gio.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define HALF "com.openwave.half"
#define HALF_PATH "/com/openwave/half"
#define HALF_DEVICE "modem:ril_0"
#define MANAGER "org.freedesktop.ModemManager1"
#define MANAGER_PATH "/org/freedesktop/ModemManager1"
#define MODEM_PATH MANAGER_PATH "/Modem/0"
#define SIM_PATH MANAGER_PATH "/SIM/0"

static const char interfaces[] =
    "<node><interface name='" HALF "1'>"
    "<method name='Negotiate'><arg type='u' direction='in'/><arg type='u' direction='in'/>"
    "<arg type='u' direction='out'/><arg type='u' direction='out'/></method>"
    "<method name='Subscribe'/><method name='Unsubscribe'/>"
    "<method name='ListDevices'><arg type='s' direction='in'/><arg type='aa{sv}' direction='out'/></method>"
    "<method name='Control'><arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='a{sv}' direction='in'/>"
    "<arg type='aa{sv}' direction='out'/></method></interface>"
    "<interface name='org.freedesktop.DBus.ObjectManager'>"
    "<method name='GetManagedObjects'><arg type='a{oa{sa{sv}}}' direction='out'/></method></interface>"
    "<interface name='" MANAGER ".Modem'><method name='Enable'><arg type='b' direction='in'/></method>"
    "<method name='SetPowerState'><arg type='u' direction='in'/></method></interface>"
    "<interface name='" MANAGER ".Sim'><property name='OperatorName' type='s' access='read'/></interface></node>";

static const char *const half_state[] = {"present=true", "sim=true", "signal=80", "carrier=Binder Network", "sim_carrier=Binder SIM",
    "numbers=+15550000000", "status=registered", "online=true", "data=no_access_point", NULL};
static const char *const manager_state[] = {"present=true", "sim=true", "signal=67", "carrier=OpenWave Test", "sim_carrier=SIM Carrier",
    "numbers=+10000000000", "state=8", "power=3", "low_power=true", NULL};

static gboolean half;
static GHashTable *state, *subscribers;
static GString *calls;
static gint64 changes;

static const char *text(const char *key) { const char *value = g_hash_table_lookup(state, key); return value ? value : ""; }
static gboolean is(const char *key, const char *value) { return !strcmp(text(key), value); }
static gboolean yes(const char *key) { return is(key, "true"); }
static int number(const char *key) { return (int)g_ascii_strtoll(text(key), NULL, 10); }
static void set(const char *key, const char *value) { g_hash_table_replace(state, g_strdup(key), g_strdup(value)); }

static void change(const char *const *words)
{
    for (; *words; ++words) {
        char **pair = g_strsplit(*words, "=", 2);
        if (pair[0] && pair[1]) set(pair[0], pair[1]);
        g_strfreev(pair);
    }
}

G_GNUC_PRINTF(1, 2) static void asked(const char *format, ...)
{
    va_list values;
    va_start(values, format);
    if (calls->len) g_string_append(calls, ", ");
    g_string_append_vprintf(calls, format, values);
    va_end(values);
}

/* HALF */

static GVariant *half_device(void)
{
    gboolean online = yes("online"), registered = online && (is("status", "registered") || is("status", "roaming"));
    GVariantDict device;
    g_variant_dict_init(&device, NULL);
    g_variant_dict_insert(&device, "id", "s", HALF_DEVICE);
    g_variant_dict_insert(&device, "subsystem", "s", "modem");
    g_variant_dict_insert(&device, "radio", "b", online);
    g_variant_dict_insert(&device, "sim", "s", yes("sim") ? "ready" : "absent");
    g_variant_dict_insert(&device, "registration", "s", !online ? "unknown" : is("status", "registered") ? "home" : text("status"));
    g_variant_dict_insert(&device, "operator", "s", registered ? text("carrier") : "");
    g_variant_dict_insert(&device, "provider", "s", yes("sim") ? text("sim_carrier") : "");
    if (registered) g_variant_dict_insert(&device, "strength", "x", (gint64)number("signal"));
    g_variant_dict_insert(&device, "data", "s", text("data"));
    g_variant_dict_insert(&device, "data_changes", "x", changes);
    return g_variant_dict_end(&device);
}

static GVariant *half_data(void)
{
    GVariantDict data;
    g_variant_dict_init(&data, NULL);
    g_variant_dict_insert(&data, "roaming", "b", yes("roaming"));
    for (const char *const *key = (const char *const[]){"name", "user", "protocol", NULL}; *key; ++key)
        g_variant_dict_insert(&data, *key, "s", text(*key));
    char **link = g_strsplit(is("data", "on") ? text("link") : "", " ", -1);
    for (char **word = link; word[0] && word[1]; word += 2) {
        if (g_str_has_prefix(word[0], "prefix")) g_variant_dict_insert(&data, word[0], "x", g_ascii_strtoll(word[1], NULL, 10));
        else g_variant_dict_insert(&data, word[0], "s", strcmp(word[1], "-") ? word[1] : "");
    }
    g_strfreev(link);
    return g_variant_dict_end(&data);
}

static char *half_number(void)
{
    char **numbers = g_strsplit(yes("sim") ? text("numbers") : "", "|", -1), *found = NULL;
    for (char **value = numbers; *value && !found; ++value)
        if (*g_strstrip(*value)) found = g_strdup(*value);
    g_strfreev(numbers);
    return found ? found : g_strdup("");
}

static void half_signal(GDBusConnection *bus, const char *signal, GVariant *device)
{
    GHashTableIter all;
    gpointer name;
    g_variant_ref_sink(device);
    g_hash_table_iter_init(&all, subscribers);
    while (g_hash_table_iter_next(&all, &name, NULL))
        g_dbus_connection_emit_signal(bus, name, HALF_PATH, HALF "1", signal, g_variant_new("(@a{sv})", device), NULL);
    g_variant_unref(device);
}

static void half_control(GDBusConnection *bus, const char *operation, GVariant *values, GDBusMethodInvocation *call)
{
    gboolean on = FALSE;
    GVariant *answer = NULL;
    g_variant_lookup(values, "on", "b", &on);
    if (!strcmp(operation, "subscriber_number")) {
        char *own = half_number();
        GVariantDict found;
        g_variant_dict_init(&found, NULL);
        g_variant_dict_insert(&found, "number", "s", own);
        answer = g_variant_dict_end(&found);
        g_free(own);
    } else if (!strcmp(operation, "data_settings")) {
        answer = half_data();
    }
    GVariantBuilder answers;
    g_variant_builder_init(&answers, G_VARIANT_TYPE("aa{sv}"));
    if (answer) g_variant_builder_add_value(&answers, answer);
    g_dbus_method_invocation_return_value(call, g_variant_new("(aa{sv})", &answers));
    if (answer) return;
    if (!strcmp(operation, "connect_data")) {
        asked("connect");
        if (!yes("data_refuse")) set("data", "on");
    } else if (!strcmp(operation, "set_data_roaming")) {
        asked("roaming %s", on ? "on" : "off");
        set("roaming", on ? "true" : "false");
    } else if (!strcmp(operation, "set_access_point")) {
        for (const char *const *key = (const char *const[]){"name", "user", "password", "protocol", NULL}; *key; ++key) {
            const char *value = "";
            g_variant_lookup(values, *key, "&s", &value);
            set(*key, value);
        }
        asked("access point %s %s %s %s", text("name"), text("user"), text("password"), text("protocol"));
        set("data", "ready");
    } else if (!strcmp(operation, "set_data")) {
        asked("data %s", on ? "on" : "off");
        set("data", !on ? "off" : *text("name") ? "ready" : "no_access_point");
    } else {
        asked("radio %s", on ? "on" : "off");
        if (yes("refuse") || yes("online") == on) return;
        set("online", on ? "true" : "false");
        --changes;
    }
    ++changes;
    half_signal(bus, "DeviceChanged", half_device());
}

static void half_call(GDBusConnection *bus, const char *sender, const char *method, GVariant *values, GDBusMethodInvocation *call)
{
    if (!strcmp(method, "Negotiate")) {
        g_dbus_method_invocation_return_value(call, g_variant_new("(uu)", 1, 1));
    } else if (!strcmp(method, "Subscribe")) {
        g_hash_table_add(subscribers, g_strdup(sender));
        g_dbus_method_invocation_return_value(call, NULL);
    } else if (!strcmp(method, "Unsubscribe")) {
        g_hash_table_remove(subscribers, sender);
        g_dbus_method_invocation_return_value(call, NULL);
    } else if (!strcmp(method, "ListDevices")) {
        const char *kind;
        g_variant_get(values, "(&s)", &kind);
        GVariantBuilder devices;
        g_variant_builder_init(&devices, G_VARIANT_TYPE("aa{sv}"));
        if (yes("present") && (!*kind || !strcmp(kind, "modem"))) g_variant_builder_add_value(&devices, half_device());
        g_dbus_method_invocation_return_value(call, g_variant_new("(aa{sv})", &devices));
    } else {
        const char *device, *operation;
        GVariant *words;
        g_variant_get(values, "(&s&s@a{sv})", &device, &operation, &words);
        if (strcmp(device, HALF_DEVICE) || !yes("present"))
            g_dbus_method_invocation_return_dbus_error(call, HALF ".Error.NotFound", "no such device");
        else half_control(bus, operation, words, call);
        g_variant_unref(words);
    }
}

/* ModemManager */

static GVariant *manager_modem(void)
{
    GVariantDict modem;
    char **numbers = g_strsplit(text("numbers"), "|", -1);
    g_variant_dict_init(&modem, NULL);
    g_variant_dict_insert(&modem, "State", "i", number("state"));
    g_variant_dict_insert(&modem, "PowerState", "u", number("power"));
    g_variant_dict_insert(&modem, "SignalQuality", "(ub)", number("signal"), TRUE);
    g_variant_dict_insert(&modem, "Sim", "o", yes("sim") ? SIM_PATH : "/");
    g_variant_dict_insert(&modem, "OwnNumbers", "^as", numbers);
    g_strfreev(numbers);
    return g_variant_dict_end(&modem);
}

static GVariant *manager_network(void)
{
    GVariantDict network;
    g_variant_dict_init(&network, NULL);
    g_variant_dict_insert(&network, "OperatorName", "s", text("carrier"));
    return g_variant_dict_end(&network);
}

static GVariant *manager_interfaces(void)
{
    GVariantBuilder all;
    g_variant_builder_init(&all, G_VARIANT_TYPE("a{sa{sv}}"));
    g_variant_builder_add(&all, "{s@a{sv}}", MANAGER ".Modem", manager_modem());
    g_variant_builder_add(&all, "{s@a{sv}}", MANAGER ".Modem.Modem3gpp", manager_network());
    return g_variant_builder_end(&all);
}

static void manager_announce(GDBusConnection *bus)
{
    for (int network = 0; network < 2; ++network)
        g_dbus_connection_emit_signal(bus, NULL, MODEM_PATH, "org.freedesktop.DBus.Properties", "PropertiesChanged",
            g_variant_new("(s@a{sv}as)", network ? MANAGER ".Modem.Modem3gpp" : MANAGER ".Modem",
                network ? manager_network() : manager_modem(), NULL), NULL);
}

static void manager_call(GDBusConnection *bus, const char *method, GVariant *values, GDBusMethodInvocation *call)
{
    if (!strcmp(method, "GetManagedObjects")) {
        GVariantBuilder objects;
        g_variant_builder_init(&objects, G_VARIANT_TYPE("a{oa{sa{sv}}}"));
        if (yes("present")) g_variant_builder_add(&objects, "{o@a{sa{sv}}}", MODEM_PATH, manager_interfaces());
        g_dbus_method_invocation_return_value(call, g_variant_new("(a{oa{sa{sv}}})", &objects));
        return;
    }
    gboolean enable = FALSE, power = !strcmp(method, "SetPowerState");
    guint wanted = 0;
    g_variant_get(values, power ? "(u)" : "(b)", power ? (void *)&wanted : (void *)&enable);
    if (power) asked("power %u", wanted);
    else asked(enable ? "enable" : "disable");
    if (yes("refuse")) {
        g_dbus_method_invocation_return_dbus_error(call, MANAGER ".Error.Core.Failed", "refused");
    } else if (power && !yes("low_power")) {
        g_dbus_method_invocation_return_dbus_error(call, MANAGER ".Error.Core.Unsupported", "unsupported");
    } else {
        char *level = g_strdup_printf("%u", power ? wanted : 3);
        if (power || enable) set("power", level);
        set("state", enable ? "8" : "3");
        g_free(level);
        g_dbus_method_invocation_return_value(call, NULL);
    }
    manager_announce(bus);
}

static void called(GDBusConnection *bus, const char *sender, const char *path, const char *interface, const char *method,
                   GVariant *values, GDBusMethodInvocation *call, gpointer data)
{
    (void)path; (void)interface; (void)data;
    if (half) half_call(bus, sender, method, values, call);
    else manager_call(bus, method, values, call);
}

static GVariant *property(GDBusConnection *bus, const char *sender, const char *path, const char *interface, const char *name,
                          GError **error, gpointer data)
{
    (void)bus; (void)sender; (void)path; (void)interface; (void)name; (void)error; (void)data;
    return g_variant_new_string(text("sim_carrier"));
}

static void say(const char *line) { puts(line); fflush(stdout); }

static gboolean command(GIOChannel *input, GIOCondition condition, gpointer data)
{
    GDBusConnection *bus = data;
    char *line = NULL;
    (void)condition;
    if (g_io_channel_read_line(input, &line, NULL, NULL, NULL) != G_IO_STATUS_NORMAL) return G_SOURCE_REMOVE;
    if (!strcmp(g_strchomp(line), "calls")) { say(calls->str); g_free(line); return G_SOURCE_CONTINUE; }
    gboolean before = yes("present");
    GVariant *previous = half ? g_variant_ref_sink(half_device()) : NULL;
    char **words = g_strsplit(line, "\t", -1);
    change((const char *const *)words);
    ++changes;
    gboolean after = yes("present"), came = after && !before, went = before && !after;
    if (half) {
        half_signal(bus, came ? "DeviceAdded" : went ? "DeviceRemoved" : "DeviceChanged", went ? previous : half_device());
    } else if (came) {
        g_dbus_connection_emit_signal(bus, NULL, MANAGER_PATH, "org.freedesktop.DBus.ObjectManager", "InterfacesAdded",
            g_variant_new("(o@a{sa{sv}})", MODEM_PATH, manager_interfaces()), NULL);
    } else if (went) {
        const char *const names[] = {MANAGER ".Modem", MANAGER ".Modem.Modem3gpp", NULL};
        g_dbus_connection_emit_signal(bus, NULL, MANAGER_PATH, "org.freedesktop.DBus.ObjectManager", "InterfacesRemoved",
            g_variant_new("(o^as)", MODEM_PATH, names), NULL);
    } else {
        manager_announce(bus);
    }
    g_dbus_connection_flush_sync(bus, NULL, NULL);
    say("ok");
    g_clear_pointer(&previous, g_variant_unref);
    g_strfreev(words);
    g_free(line);
    return G_SOURCE_CONTINUE;
}

/* How OpenWave's services recognize HALF: its process and when it started */
static void write_record(const char *name, const char *words)
{
    char *path = g_build_filename("/run/openwave", name, NULL);
    if (!g_file_set_contents(path, words, -1, NULL) || chmod(path, 0644)) g_error("can't write %s", path);
    g_free(path);
}

static void named(GDBusConnection *bus, const char *name, gpointer data) { (void)bus; (void)name; (void)data; say("ready"); }
static void lost(GDBusConnection *bus, const char *name, gpointer loop) { (void)bus; (void)name; g_main_loop_quit(loop); }

int main(int count, char **words)
{
    GError *error = NULL;
    if (count < 2) return 2;
    half = !strcmp(words[1], "half");
    state = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    subscribers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    calls = g_string_new(NULL);
    change(half ? half_state : manager_state);
    change((const char *const *)words + 2);
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &error);
    if (!bus) g_error("%s", error->message);
    if (half) {
        char *stat = NULL;
        if (!g_file_get_contents("/proc/self/stat", &stat, NULL, &error)) g_error("%s", error->message);
        char **fields = g_strsplit(strrchr(stat, ')') + 2, " ", -1);
        char *pid = g_strdup_printf("%d\n", getpid()), *identity = g_strdup_printf("%d 0 %s\n", getpid(), fields[19]);
        write_record("half.pid", pid);
        write_record("half.pid.identity", identity);
        g_free(stat); g_free(pid); g_free(identity);
        g_strfreev(fields);
    }
    GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(interfaces, &error);
    if (!node) g_error("%s", error->message);
    static const GDBusInterfaceVTable table = {.method_call = called, .get_property = property};
    static const char *const paths[] = {HALF_PATH, MANAGER_PATH, MODEM_PATH, SIM_PATH};
    for (int i = half ? 0 : 1; i < (half ? 1 : 4); ++i)
        if (!g_dbus_connection_register_object(bus, paths[i], node->interfaces[i], &table, NULL, NULL, &error)) g_error("%s", error->message);
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    g_bus_own_name_on_connection(bus, half ? HALF : MANAGER, G_BUS_NAME_OWNER_FLAGS_NONE, named, lost, loop, NULL);
    GIOChannel *input = g_io_channel_unix_new(STDIN_FILENO);
    g_io_channel_set_encoding(input, NULL, NULL);
    g_io_add_watch(input, G_IO_IN | G_IO_HUP, command, bus);
    g_main_loop_run(loop);
    return 0;
}
