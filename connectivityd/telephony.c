#include "telephony.h"
#include "mobile_data.h"

#include <glib-unix.h>

struct Telephony {
    half_client *client;
    char *modem;
    gboolean enabled;
    gboolean apply;
    gboolean stale;
};

static void apply_power(struct Telephony *telephony)
{
    half_property on = {"on", HALF_VALUE_BOOLEAN, NULL, telephony->enabled, 0};
    telephony->apply = FALSE;
    int result = half_control(telephony->client, telephony->modem, "set_radio", &on, 1, NULL);
    if (result != HALF_OK)
        g_printerr("connectivityd: could not switch the modem: %s\n", half_strerror(result));
}

static char *clean_text(const char *text)
{
    if (!text)
        return NULL;
    char *copy = g_strstrip(g_strdup(text));
    if (*copy)
        return copy;
    g_free(copy);
    return NULL;
}

static char *subscriber_number(struct Telephony *telephony)
{
    half_list *reply = NULL;
    if (half_control(telephony->client, telephony->modem, "subscriber_number", NULL, 0, &reply) != HALF_OK)
        return NULL;
    char *number = clean_text(half_record_get_string(half_list_at(reply, 0), "number"));
    half_list_free(reply);
    return number;
}

static void read_modem(struct Telephony *telephony, const half_record *modem, CellularReading *reading)
{
    const char *sim = half_record_get_string(modem, "sim");
    const char *registration = half_record_get_string(modem, "registration");
    reading->modem = TRUE;
    reading->sim = !g_strcmp0(sim, "ready") || !g_strcmp0(sim, "pin") || !g_strcmp0(sim, "puk");
    if (!g_strcmp0(registration, "home") || !g_strcmp0(registration, "roaming")) {
        int64_t strength = 0;
        if (half_record_get_integer(modem, "strength", &strength) == HALF_OK)
            reading->strength = (guint32) CLAMP(strength, 0, 100);
        if (reading->sim)
            reading->carrier = clean_text(half_record_get_string(modem, "operator"));
    }
    if (reading->sim) {
        if (!reading->carrier)
            reading->carrier = clean_text(half_record_get_string(modem, "provider"));
        reading->number = subscriber_number(telephony);
    }
}

static void read_mobile_data(Service *service, const half_record *modem)
{
    struct Telephony *telephony = service->telephony;
    const char *state = half_record_get_string(modem, "data");
    half_list *reply = NULL;
    if (state && g_strcmp0(state, "unavailable")
            && half_control(telephony->client, telephony->modem, "data_settings", NULL, 0, &reply) != HALF_OK)
        state = NULL;
    update_mobile_data(service, state, half_list_at(reply, 0));
    half_list_free(reply);
}

static void refresh(Service *service)
{
    struct Telephony *telephony = service->telephony;
    CellularReading reading = {0};
    half_list *modems = NULL;
    const half_record *first = NULL;
    if (half_list_devices(telephony->client, "modem", &modems) == HALF_OK)
        for (size_t i = 0; i < half_list_size(modems); ++i) {
            const half_record *modem = half_list_at(modems, i);
            if (!first || g_strcmp0(half_record_get_string(modem, "id"),
                                    half_record_get_string(first, "id")) < 0)
                first = modem;
        }
    if (first) {
        const char *id = half_record_get_string(first, "id");
        if (g_strcmp0(id, telephony->modem)) {
            g_free(telephony->modem);
            telephony->modem = g_strdup(id);
            telephony->apply = TRUE;
        }
        read_modem(telephony, first, &reading);
        if (telephony->apply)
            apply_power(telephony);
        read_mobile_data(service, first);
    } else {
        g_clear_pointer(&telephony->modem, g_free);
        update_mobile_data(service, NULL, NULL);
    }
    half_list_free(modems);
    report_telephony(service, &reading);
}

static void hardware_event(half_event_type type, const half_record *record, void *data)
{
    struct Telephony *telephony = data;
    gboolean modem = !g_strcmp0(record ? half_record_get_string(record, "subsystem") : NULL, "modem");
    gboolean service = type == HALF_EVENT_SERVICE_LOST || type == HALF_EVENT_SERVICE_RESTORED
        || type == HALF_EVENT_DROPPED;
    if (service || (modem && type == HALF_EVENT_DEVICE_ADDED))
        telephony->apply = TRUE;
    if (service || modem)
        telephony->stale = TRUE;
}

static gboolean hardware_ready(int descriptor, GIOCondition condition, gpointer data)
{
    (void) descriptor;
    (void) condition;
    Service *service = data;
    struct Telephony *telephony = service->telephony;
    half_dispatch(telephony->client);
    if (telephony->stale) {
        telephony->stale = FALSE;
        refresh(service);
    }
    return G_SOURCE_CONTINUE;
}

int control_modem(Service *service, const char *operation, const half_property *arguments, size_t count)
{
    struct Telephony *telephony = service->telephony;
    if (!telephony->client || !telephony->modem)
        return HALF_ERROR_UNAVAILABLE;
    return half_control(telephony->client, telephony->modem, operation, arguments, count, NULL);
}

void connect_mobile_data(Service *service)
{
    int result = control_modem(service, "connect_data", NULL, 0);
    if (result != HALF_OK)
        g_printerr("connectivityd: could not open the data connection: %s\n", half_strerror(result));
}

void watch_telephony(Service *service)
{
    watch_mobile_data(service);
    struct Telephony *telephony = g_new0(struct Telephony, 1);
    service->telephony = telephony;
    telephony->enabled = TRUE;
    if (half_client_new(&telephony->client) != HALF_OK) {
        g_printerr("connectivityd: no hardware service: %s\n", half_client_error_detail(NULL));
        return;
    }
    g_unix_fd_add(half_get_fd(telephony->client), G_IO_IN, hardware_ready, service);
    int result = half_subscribe(telephony->client, hardware_event, telephony);
    if (result != HALF_OK)
        g_printerr("connectivityd: cannot watch the modem: %s\n", half_strerror(result));
    refresh(service);
}

void set_telephony_enabled(Service *service, gboolean enabled)
{
    struct Telephony *telephony = service->telephony;
    telephony->enabled = enabled;
    telephony->apply = TRUE;
    if (telephony->client)
        refresh(service);
}
