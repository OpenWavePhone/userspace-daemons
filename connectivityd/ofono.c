#include "ofono.h"

#define OFONO "org.ofono"
#define OFONO_MANAGER OFONO ".Manager"
#define OFONO_MODEM OFONO ".Modem"
#define OFONO_SIM OFONO ".SimManager"
#define OFONO_NETWORK OFONO ".NetworkRegistration"
#define CALL_TIMEOUT_MS 3000
#define SWITCH_TIMEOUT_MS 120000

struct Ofono {
    CellularReading next;
    GCancellable *cancel;
    GHashTable *asked;
    char *path;
    char *sim_carrier;
    gboolean network;
    gboolean enabled;
    gboolean refreshing;
    gboolean stale;
};

static void refresh(Service *service);

static void finish(Service *service)
{
    struct Ofono *ofono = service->ofono;
    if (ofono->next.sim && !(ofono->next.carrier && *ofono->next.carrier)) {
        g_free(ofono->next.carrier);
        ofono->next.carrier = g_strdup(ofono->sim_carrier);
    }
    report_telephony(service, &ofono->next);
    ofono->refreshing = FALSE;
    if (ofono->stale)
        refresh(service);
}

static GVariant *read_properties(Service *service, GObject *source, GAsyncResult *result)
{
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        g_clear_error(&error);
        return NULL;
    }
    g_clear_error(&error);
    GVariant *properties = reply ? g_variant_get_child_value(reply, 0) : NULL;
    if (reply)
        g_variant_unref(reply);
    if (!properties)
        finish(service);
    return properties;
}

static void ask(Service *service, const char *path, const char *interface,
                GAsyncReadyCallback done)
{
    g_dbus_connection_call(service->bus, OFONO, path, interface, "GetProperties", NULL,
        G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NO_AUTO_START, CALL_TIMEOUT_MS,
        service->ofono->cancel, done, service);
}

static void network_read(GObject *source, GAsyncResult *result, gpointer data)
{
    GVariant *properties = read_properties(data, source, result);
    if (!properties)
        return;
    Service *service = data;
    CellularReading *next = &service->ofono->next;
    const char *status = NULL;
    const char *name = NULL;
    guchar strength = 0;
    g_variant_lookup(properties, "Status", "&s", &status);
    if (g_strcmp0(status, "registered") == 0 || g_strcmp0(status, "roaming") == 0) {
        if (g_variant_lookup(properties, "Strength", "y", &strength))
            next->strength = MIN((guint32) strength, 100u);
        if (next->sim && g_variant_lookup(properties, "Name", "&s", &name))
            next->carrier = g_strstrip(g_strdup(name));
    }
    g_variant_unref(properties);
    finish(service);
}

static void read_network(Service *service)
{
    if (service->ofono->network)
        ask(service, service->ofono->path, OFONO_NETWORK, network_read);
    else
        finish(service);
}

static void sim_read(GObject *source, GAsyncResult *result, gpointer data)
{
    GVariant *properties = read_properties(data, source, result);
    if (!properties)
        return;
    Service *service = data;
    struct Ofono *ofono = service->ofono;
    gboolean present = FALSE;
    g_variant_lookup(properties, "Present", "b", &present);
    if (present) {
        ofono->next.sim = TRUE;
        const char *carrier = NULL;
        if (g_variant_lookup(properties, "ServiceProviderName", "&s", &carrier))
            ofono->sim_carrier = g_strstrip(g_strdup(carrier));
        const char **numbers = NULL;
        if (g_variant_lookup(properties, "SubscriberNumbers", "^a&s", &numbers)) {
            for (guint i = 0; numbers[i] && !ofono->next.number; ++i) {
                char *number = g_strstrip(g_strdup(numbers[i]));
                if (*number)
                    ofono->next.number = number;
                else
                    g_free(number);
            }
            g_free(numbers);
        }
    }
    g_variant_unref(properties);
    read_network(service);
}

static void power_switched(GObject *source, GAsyncResult *result, gpointer data)
{
    (void) data;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (reply)
        g_variant_unref(reply);
    else
        g_printerr("connectivityd: could not switch the oFono modem: %s\n", error->message);
    g_clear_error(&error);
}

static void apply_power(Service *service, const char *path, GVariant *modem)
{
    struct Ofono *ofono = service->ofono;
    gboolean powered = FALSE;
    gboolean online = FALSE;
    g_variant_lookup(modem, "Powered", "b", &powered);
    g_variant_lookup(modem, "Online", "b", &online);
    const char *property = NULL;
    if (ofono->enabled && !powered)
        property = "Powered";
    else if (ofono->enabled ? !online : online)
        property = "Online";
    if (!property)
        return;
    int request = 1 + powered + online * 2 + ofono->enabled * 4;
    if (GPOINTER_TO_INT(g_hash_table_lookup(ofono->asked, path)) == request)
        return;
    g_hash_table_insert(ofono->asked, g_strdup(path), GINT_TO_POINTER(request));
    g_dbus_connection_call(service->bus, OFONO, path, OFONO_MODEM, "SetProperty",
        g_variant_new("(sv)", property, g_variant_new_boolean(ofono->enabled)), NULL,
        G_DBUS_CALL_FLAGS_NO_AUTO_START, SWITCH_TIMEOUT_MS, NULL, power_switched, NULL);
}

static void modems_read(GObject *source, GAsyncResult *result, gpointer data)
{
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        g_clear_error(&error);
        return;
    }
    g_clear_error(&error);
    Service *service = data;
    struct Ofono *ofono = service->ofono;
    clear_cellular_reading(&ofono->next);
    g_clear_pointer(&ofono->path, g_free);
    g_clear_pointer(&ofono->sim_carrier, g_free);
    ofono->network = FALSE;
    gboolean sim = FALSE;
    if (reply) {
        GVariant *modems = g_variant_get_child_value(reply, 0);
        GVariantIter iter;
        g_variant_iter_init(&iter, modems);
        const char *path = NULL;
        GVariant *properties = NULL;
        while (g_variant_iter_next(&iter, "(&o@a{sv})", &path, &properties)) {
            apply_power(service, path, properties);
            if (!ofono->path || g_strcmp0(path, ofono->path) < 0) {
                g_free(ofono->path);
                ofono->path = g_strdup(path);
                ofono->next.modem = TRUE;
                sim = FALSE;
                ofono->network = FALSE;
                const char **interfaces = NULL;
                if (g_variant_lookup(properties, "Interfaces", "^a&s", &interfaces)) {
                    sim = g_strv_contains(interfaces, OFONO_SIM);
                    ofono->network = g_strv_contains(interfaces, OFONO_NETWORK);
                    g_free(interfaces);
                }
            }
            g_variant_unref(properties);
        }
        g_variant_unref(modems);
        g_variant_unref(reply);
    }
    if (sim)
        ask(service, ofono->path, OFONO_SIM, sim_read);
    else
        read_network(service);
}

static void refresh(Service *service)
{
    struct Ofono *ofono = service->ofono;
    if (ofono->refreshing) {
        ofono->stale = TRUE;
        return;
    }
    ofono->refreshing = TRUE;
    ofono->stale = FALSE;
    g_dbus_connection_call(service->bus, OFONO, "/", OFONO_MANAGER, "GetModems", NULL,
        G_VARIANT_TYPE("(a(oa{sv}))"), G_DBUS_CALL_FLAGS_NO_AUTO_START, CALL_TIMEOUT_MS,
        ofono->cancel, modems_read, service);
}

static void ofono_appeared(GDBusConnection *bus, const char *name, const char *owner, gpointer data)
{
    (void) bus;
    (void) name;
    (void) owner;
    refresh(data);
}

static void ofono_vanished(GDBusConnection *bus, const char *name, gpointer data)
{
    (void) bus;
    (void) name;
    Service *service = data;
    struct Ofono *ofono = service->ofono;
    g_cancellable_cancel(ofono->cancel);
    g_object_unref(ofono->cancel);
    ofono->cancel = g_cancellable_new();
    ofono->refreshing = FALSE;
    ofono->stale = FALSE;
    g_hash_table_remove_all(ofono->asked);
    clear_cellular_reading(&ofono->next);
    report_telephony(service, &ofono->next);
}

static void property_changed(GDBusConnection *bus, const char *sender, const char *path,
                             const char *interface, const char *signal,
                             GVariant *parameters, gpointer data)
{
    (void) bus;
    (void) sender;
    (void) path;
    (void) signal;
    (void) parameters;
    if (g_str_equal(interface, OFONO_MODEM) || g_str_equal(interface, OFONO_SIM)
            || g_str_equal(interface, OFONO_NETWORK))
        refresh(data);
}

static void modem_list_changed(GDBusConnection *bus, const char *sender, const char *path,
                               const char *interface, const char *signal,
                               GVariant *parameters, gpointer data)
{
    (void) bus;
    (void) sender;
    (void) path;
    (void) interface;
    (void) signal;
    (void) parameters;
    refresh(data);
}

void watch_ofono(Service *service)
{
    service->ofono = g_new0(struct Ofono, 1);
    service->ofono->cancel = g_cancellable_new();
    service->ofono->asked = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    service->ofono->enabled = TRUE;
    g_bus_watch_name_on_connection(service->bus, OFONO, G_BUS_NAME_WATCHER_FLAGS_NONE,
                                   ofono_appeared, ofono_vanished, service, NULL);
    g_dbus_connection_signal_subscribe(service->bus, OFONO, NULL, "PropertyChanged", NULL, NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, property_changed, service, NULL);
    g_dbus_connection_signal_subscribe(service->bus, OFONO, OFONO_MANAGER, NULL, "/", NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, modem_list_changed, service, NULL);
}

void set_ofono_enabled(Service *service, gboolean enabled)
{
    struct Ofono *ofono = service->ofono;
    ofono->enabled = enabled;
    g_hash_table_remove_all(ofono->asked);
    refresh(service);
}
