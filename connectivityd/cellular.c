#include "cellular.h"
#include "telephony.h"

#define MODEM_MANAGER "org.freedesktop.ModemManager1"
#define MODEM_MANAGER_PATH "/org/freedesktop/ModemManager1"
#define MODEM_INTERFACE MODEM_MANAGER ".Modem"
#define MODEM_3GPP_INTERFACE MODEM_MANAGER ".Modem.Modem3gpp"
#define SIM_INTERFACE MODEM_MANAGER ".Sim"
#define CALL_TIMEOUT_MS 3000
#define POWER_TIMEOUT_MS 120000
#define STATE_LOCKED 2
#define STATE_DISABLED 3
#define STATE_ENABLED 6
#define POWER_LOW 2

typedef struct {
    Service *service;
    char *path;
} RadioRequest;

struct Cellular {
    CellularReading shown;
    CellularReading managed;
    CellularReading telephony;
    CellularReading next;
    GCancellable *cancel;
    GHashTable *asked;
    gboolean enabled;
    gboolean refreshing;
    gboolean stale;
};

static void refresh(Service *service);

void clear_cellular_reading(CellularReading *reading)
{
    g_free(reading->carrier);
    g_free(reading->number);
    *reading = (CellularReading){0};
}

static void take_reading(CellularReading *into, CellularReading *from)
{
    clear_cellular_reading(into);
    *into = *from;
    *from = (CellularReading){0};
}

static void show(Service *service)
{
    struct Cellular *cellular = service->cellular;
    CellularReading *shown = &cellular->shown;
    const CellularReading *chosen = cellular->managed.modem ? &cellular->managed
                                                            : &cellular->telephony;
    if (shown->modem == chosen->modem && shown->sim == chosen->sim
            && shown->strength == chosen->strength && !g_strcmp0(shown->carrier, chosen->carrier)
            && !g_strcmp0(shown->number, chosen->number))
        return;
    CellularReading copy = *chosen;
    copy.carrier = g_strdup(chosen->carrier);
    copy.number = g_strdup(chosen->number);
    take_reading(shown, &copy);
    emit_state(service);
}

static void publish(Service *service)
{
    take_reading(&service->cellular->managed, &service->cellular->next);
    show(service);
}

void report_telephony(Service *service, CellularReading *reading)
{
    take_reading(&service->cellular->telephony, reading);
    show(service);
}

static void finish(Service *service)
{
    publish(service);
    service->cellular->refreshing = FALSE;
    if (service->cellular->stale)
        refresh(service);
}

static char *read_modem(GVariant *interfaces, CellularReading *reading)
{
    GVariant *modem = g_variant_lookup_value(interfaces, MODEM_INTERFACE, G_VARIANT_TYPE("a{sv}"));
    char *unnamed_sim = NULL;
    guint32 quality = 0;
    gboolean recent = FALSE;
    const char *sim = NULL;
    reading->modem = TRUE;
    if (g_variant_lookup(modem, "SignalQuality", "(ub)", &quality, &recent))
        reading->strength = MIN(quality, 100u);
    if (g_variant_lookup(modem, "Sim", "&o", &sim) && !g_str_equal(sim, "/")) {
        reading->sim = TRUE;
        GVariant *network = g_variant_lookup_value(interfaces, MODEM_3GPP_INTERFACE,
                                                   G_VARIANT_TYPE("a{sv}"));
        const char *carrier = NULL;
        if (network && g_variant_lookup(network, "OperatorName", "&s", &carrier))
            reading->carrier = g_strstrip(g_strdup(carrier));
        if (network)
            g_variant_unref(network);
        const char **numbers = NULL;
        if (g_variant_lookup(modem, "OwnNumbers", "^a&s", &numbers)) {
            for (guint i = 0; numbers[i] && !reading->number; ++i) {
                char *number = g_strstrip(g_strdup(numbers[i]));
                if (*number)
                    reading->number = number;
                else
                    g_free(number);
            }
            g_free(numbers);
        }
        if (!reading->carrier || !*reading->carrier)
            unnamed_sim = g_strdup(sim);
    }
    g_variant_unref(modem);
    return unnamed_sim;
}

static char *read_first_modem(GVariant *reply, CellularReading *reading)
{
    GVariant *objects = g_variant_get_child_value(reply, 0);
    GVariantIter iter;
    g_variant_iter_init(&iter, objects);
    const char *path = NULL;
    GVariant *interfaces = NULL;
    char *first_path = NULL;
    GVariant *first = NULL;
    while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &path, &interfaces)) {
        GVariant *modem = g_variant_lookup_value(interfaces, MODEM_INTERFACE,
                                                 G_VARIANT_TYPE("a{sv}"));
        if (modem && (!first_path || g_strcmp0(path, first_path) < 0)) {
            g_free(first_path);
            first_path = g_strdup(path);
            g_clear_pointer(&first, g_variant_unref);
            first = g_variant_ref(interfaces);
        }
        if (modem)
            g_variant_unref(modem);
        g_variant_unref(interfaces);
    }
    char *unnamed_sim = first ? read_modem(first, reading) : NULL;
    g_clear_pointer(&first, g_variant_unref);
    g_free(first_path);
    g_variant_unref(objects);
    return unnamed_sim;
}

static void power_switched(GObject *source, GAsyncResult *result, gpointer data)
{
    (void) data;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (reply)
        g_variant_unref(reply);
    else
        g_printerr("connectivityd: could not switch the modem: %s\n", error->message);
    g_clear_error(&error);
}

static void switch_modem(Service *service, const char *path, gboolean enabled)
{
    g_dbus_connection_call(service->bus, MODEM_MANAGER, path, MODEM_INTERFACE, "Enable",
        g_variant_new("(b)", enabled), NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, POWER_TIMEOUT_MS,
        NULL, power_switched, NULL);
}

static void radio_switched_off(GObject *source, GAsyncResult *result, gpointer data)
{
    RadioRequest *request = data;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (reply) {
        g_variant_unref(reply);
    } else {
        g_printerr("connectivityd: could not turn the modem radio off, disabling the modem: %s\n",
                   error->message);
        if (!request->service->cellular->enabled)
            switch_modem(request->service, request->path, FALSE);
    }
    g_clear_error(&error);
    g_free(request->path);
    g_free(request);
}

static void switch_radio_off(Service *service, const char *path)
{
    RadioRequest *request = g_new(RadioRequest, 1);
    request->service = service;
    request->path = g_strdup(path);
    g_dbus_connection_call(service->bus, MODEM_MANAGER, path, MODEM_INTERFACE, "SetPowerState",
        g_variant_new("(u)", POWER_LOW), NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, POWER_TIMEOUT_MS,
        NULL, radio_switched_off, request);
}

static void apply_power(Service *service, GVariant *reply)
{
    struct Cellular *cellular = service->cellular;
    GVariant *objects = g_variant_get_child_value(reply, 0);
    GVariantIter iter;
    g_variant_iter_init(&iter, objects);
    const char *path = NULL;
    GVariant *interfaces = NULL;
    while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &path, &interfaces)) {
        GVariant *modem = g_variant_lookup_value(interfaces, MODEM_INTERFACE,
                                                 G_VARIANT_TYPE("a{sv}"));
        gint32 state = 0;
        guint32 power = 0;
        gboolean wanted = FALSE;
        if (modem && g_variant_lookup(modem, "State", "i", &state)) {
            g_variant_lookup(modem, "PowerState", "u", &power);
            wanted = cellular->enabled ? state == STATE_DISABLED
                : power != POWER_LOW
                    && (state == STATE_LOCKED || state == STATE_DISABLED || state >= STATE_ENABLED);
        }
        if (wanted) {
            int request = (state * 8 + (int) power) * 2 + cellular->enabled;
            if (GPOINTER_TO_INT(g_hash_table_lookup(cellular->asked, path)) != request) {
                g_hash_table_insert(cellular->asked, g_strdup(path), GINT_TO_POINTER(request));
                if (cellular->enabled)
                    switch_modem(service, path, TRUE);
                else
                    switch_radio_off(service, path);
            }
        }
        if (modem)
            g_variant_unref(modem);
        g_variant_unref(interfaces);
    }
    g_variant_unref(objects);
}

static void sim_read(GObject *source, GAsyncResult *result, gpointer data)
{
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        g_clear_error(&error);
        return;
    }
    g_clear_error(&error);
    Service *service = data;
    if (reply) {
        GVariant *value = NULL;
        g_variant_get(reply, "(v)", &value);
        if (g_variant_is_of_type(value, G_VARIANT_TYPE_STRING)) {
            g_free(service->cellular->next.carrier);
            service->cellular->next.carrier = g_strstrip(g_variant_dup_string(value, NULL));
        }
        g_variant_unref(value);
        g_variant_unref(reply);
    }
    finish(service);
}

static void objects_read(GObject *source, GAsyncResult *result, gpointer data)
{
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        g_clear_error(&error);
        return;
    }
    g_clear_error(&error);
    Service *service = data;
    struct Cellular *cellular = service->cellular;
    clear_cellular_reading(&cellular->next);
    char *unnamed_sim = NULL;
    if (reply) {
        unnamed_sim = read_first_modem(reply, &cellular->next);
        apply_power(service, reply);
        g_variant_unref(reply);
    }
    if (unnamed_sim) {
        g_dbus_connection_call(service->bus, MODEM_MANAGER, unnamed_sim,
            "org.freedesktop.DBus.Properties", "Get",
            g_variant_new("(ss)", SIM_INTERFACE, "OperatorName"), G_VARIANT_TYPE("(v)"),
            G_DBUS_CALL_FLAGS_NO_AUTO_START, CALL_TIMEOUT_MS, cellular->cancel, sim_read, service);
        g_free(unnamed_sim);
        return;
    }
    finish(service);
}

static void refresh(Service *service)
{
    struct Cellular *cellular = service->cellular;
    if (cellular->refreshing) {
        cellular->stale = TRUE;
        return;
    }
    cellular->refreshing = TRUE;
    cellular->stale = FALSE;
    g_dbus_connection_call(service->bus, MODEM_MANAGER, MODEM_MANAGER_PATH,
        "org.freedesktop.DBus.ObjectManager", "GetManagedObjects", NULL,
        G_VARIANT_TYPE("(a{oa{sa{sv}}})"), G_DBUS_CALL_FLAGS_NO_AUTO_START,
        CALL_TIMEOUT_MS, cellular->cancel, objects_read, service);
}

static void modem_manager_appeared(GDBusConnection *bus, const char *name,
                                   const char *owner, gpointer data)
{
    (void) bus;
    (void) name;
    (void) owner;
    refresh(data);
}

static void modem_manager_vanished(GDBusConnection *bus, const char *name, gpointer data)
{
    (void) bus;
    (void) name;
    Service *service = data;
    struct Cellular *cellular = service->cellular;
    g_cancellable_cancel(cellular->cancel);
    g_object_unref(cellular->cancel);
    cellular->cancel = g_cancellable_new();
    cellular->refreshing = FALSE;
    cellular->stale = FALSE;
    g_hash_table_remove_all(cellular->asked);
    clear_cellular_reading(&cellular->next);
    publish(service);
}

static void modem_manager_changed(GDBusConnection *bus, const char *sender, const char *path,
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

void watch_cellular(Service *service)
{
    service->cellular = g_new0(struct Cellular, 1);
    service->cellular->cancel = g_cancellable_new();
    service->cellular->asked = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    service->cellular->enabled = TRUE;
    g_bus_watch_name_on_connection(service->bus, MODEM_MANAGER, G_BUS_NAME_WATCHER_FLAGS_NONE,
                                   modem_manager_appeared, modem_manager_vanished, service, NULL);
    g_dbus_connection_signal_subscribe(service->bus, MODEM_MANAGER,
        "org.freedesktop.DBus.Properties", "PropertiesChanged", NULL, NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, modem_manager_changed, service, NULL);
    g_dbus_connection_signal_subscribe(service->bus, MODEM_MANAGER,
        "org.freedesktop.DBus.ObjectManager", NULL, MODEM_MANAGER_PATH, NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, modem_manager_changed, service, NULL);
    watch_telephony(service);
}

void set_cellular_enabled(Service *service, gboolean enabled)
{
    struct Cellular *cellular = service->cellular;
    cellular->enabled = enabled;
    g_hash_table_remove_all(cellular->asked);
    refresh(service);
    set_telephony_enabled(service, enabled);
}

void add_cellular_state(Service *service, GVariantBuilder *state)
{
    const CellularReading *shown = service->cellular ? &service->cellular->shown : NULL;
    g_variant_builder_add(state, "{sv}", "cellularModemAvailable",
                          g_variant_new_boolean(shown && shown->modem));
    g_variant_builder_add(state, "{sv}", "cellularSimPresent",
                          g_variant_new_boolean(shown && shown->sim));
    g_variant_builder_add(state, "{sv}", "cellularStrength",
                          g_variant_new_uint32(shown ? shown->strength : 0));
    g_variant_builder_add(state, "{sv}", "cellularOperator",
                          g_variant_new_string(shown && shown->carrier ? shown->carrier : ""));
}

const char *cellular_number(Service *service)
{
    return service->cellular && service->cellular->shown.number ? service->cellular->shown.number : "";
}
