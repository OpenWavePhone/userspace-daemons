#include "mobile_data.h"
#include "telephony.h"
#include <arpa/inet.h>

/* Wired connections get 100 and Wi-Fi gets 600: mobile data is used when neither is there. */
#define ROUTE_METRIC 700
#define FIRST_RETRY_SECONDS 2
#define LAST_RETRY_SECONDS 900
#define STEADY_SECONDS 60
/* Always the same, so that a new connectivityd finds and replaces what an earlier one left behind. */
#define PROFILE_UUID "6d6f6269-6c65-4461-8461-4f70656e5761"

struct MobileData {
    char *state;
    char *access_point;
    char *user;
    gboolean roaming;
    char *interface;
    char *link;
    NMConnection *wanted;
    char *applied;
    gboolean busy;
    guint timer;
    guint delay;
    gint64 connected;
};

static gboolean try_connecting(gpointer data)
{
    Service *service = data;
    service->mobile_data->timer = 0;
    connect_mobile_data(service);
    return G_SOURCE_REMOVE;
}

/* The network may refuse or drop the connection at any time. Ask again, but less and less often. */
static void plan_connecting(Service *service, const char *previous)
{
    struct MobileData *mobile = service->mobile_data;
    gboolean ready = g_str_equal(mobile->state, "ready");
    gint64 now = g_get_monotonic_time();
    if (g_str_equal(mobile->state, "on")) {
        if (!g_str_equal(previous, "on"))
            mobile->connected = now;
    } else if (g_str_equal(previous, "on")) {
        if (now - mobile->connected > STEADY_SECONDS * G_USEC_PER_SEC)
            mobile->delay = 0;
    }
    if (ready && !mobile->timer) {
        mobile->timer = g_timeout_add_seconds(mobile->delay, try_connecting, service);
        mobile->delay = CLAMP(mobile->delay * 2, FIRST_RETRY_SECONDS, LAST_RETRY_SECONDS);
    } else if (!ready && mobile->timer) {
        g_source_remove(mobile->timer);
        mobile->timer = 0;
    }
    if (!ready && !g_str_equal(mobile->state, "connecting") && !g_str_equal(mobile->state, "on"))
        mobile->delay = 0;
}

static void start_over(Service *service)
{
    struct MobileData *mobile = service->mobile_data;
    if (mobile->timer)
        g_source_remove(mobile->timer);
    mobile->timer = 0;
    mobile->delay = 0;
}

static NMSetting *ip_setting(const half_record *settings, int family)
{
    gboolean ipv4 = family == AF_INET;
    NMSetting *setting = ipv4 ? nm_setting_ip4_config_new() : nm_setting_ip6_config_new();
    NMSettingIPConfig *config = NM_SETTING_IP_CONFIG(setting);
    const char *text = half_record_get_string(settings, ipv4 ? "address" : "address6");
    const char *gateway = half_record_get_string(settings, ipv4 ? "gateway" : "gateway6");
    const char *servers = half_record_get_string(settings, ipv4 ? "servers" : "servers6");
    int64_t prefix = 0;
    half_record_get_integer(settings, ipv4 ? "prefix" : "prefix6", &prefix);
    if (prefix <= 0)
        prefix = ipv4 ? 32 : 128;
    GError *error = NULL;
    NMIPAddress *address = text ? nm_ip_address_new(family, text, (guint) prefix, &error) : NULL;
    if (error)
        g_printerr("connectivityd: the modem's address %s is unusable: %s\n", text, error->message);
    g_clear_error(&error);
    if (!address) {
        g_object_set(setting, NM_SETTING_IP_CONFIG_METHOD, "disabled", NULL);
        return setting;
    }
    g_object_set(setting, NM_SETTING_IP_CONFIG_METHOD, "manual",
                 NM_SETTING_IP_CONFIG_ROUTE_METRIC, (gint64) ROUTE_METRIC, NULL);
    nm_setting_ip_config_add_address(config, address);
    nm_ip_address_unref(address);
    if (gateway && nm_utils_ipaddr_valid(family, gateway)) {
        g_object_set(setting, NM_SETTING_IP_CONFIG_GATEWAY, gateway, NULL);
    } else {
        NMIPRoute *route = nm_ip_route_new(family, ipv4 ? "0.0.0.0" : "::", 0, NULL, ROUTE_METRIC, NULL);
        nm_setting_ip_config_add_route(config, route);
        nm_ip_route_unref(route);
    }
    char **names = g_strsplit(servers ? servers : "", ",", 0);
    for (char **name = names; *name; ++name)
        if (nm_utils_ipaddr_valid(family, *name))
            nm_setting_ip_config_add_dns(config, *name);
    g_strfreev(names);
    return setting;
}

static NMConnection *profile(const half_record *settings, const char *interface)
{
    NMConnection *connection = nm_simple_connection_new();
    NMSetting *general = nm_setting_connection_new();
    g_object_set(general, NM_SETTING_CONNECTION_ID, "Mobile data", NM_SETTING_CONNECTION_UUID, PROFILE_UUID,
                 NM_SETTING_CONNECTION_INTERFACE_NAME, interface, NM_SETTING_CONNECTION_AUTOCONNECT, FALSE,
                 NM_SETTING_CONNECTION_METERED, NM_METERED_YES, NULL);
    nm_connection_add_setting(connection, general);
    nm_connection_add_setting(connection, ip_setting(settings, AF_INET));
    nm_connection_add_setting(connection, ip_setting(settings, AF_INET6));
    return connection;
}

static char *describe_link(const half_record *settings)
{
    static const char *const keys[] = {"interface", "address", "gateway", "servers",
                                       "address6", "gateway6", "servers6"};
    if (!settings || !half_record_get_string(settings, "interface"))
        return NULL;
    int64_t prefix = 0, prefix6 = 0;
    half_record_get_integer(settings, "prefix", &prefix);
    half_record_get_integer(settings, "prefix6", &prefix6);
    GString *text = g_string_new(NULL);
    for (guint i = 0; i < G_N_ELEMENTS(keys); ++i) {
        const char *value = half_record_get_string(settings, keys[i]);
        g_string_append_printf(text, "%s|", value ? value : "");
    }
    g_string_append_printf(text, "%d|%d", (int) prefix, (int) prefix6);
    return g_string_free(text, FALSE);
}

static void profile_done(Service *service, const char *action, GError *error)
{
    if (error)
        g_printerr("connectivityd: could not %s mobile data: %s\n", action, error->message);
    g_clear_error(&error);
    service->mobile_data->busy = FALSE;
    refresh_mobile_profile(service, FALSE);
    emit_state(service);
}

static void profile_deleted(GObject *source, GAsyncResult *result, gpointer data)
{
    GError *error = NULL;
    nm_remote_connection_delete_finish(NM_REMOTE_CONNECTION(source), result, &error);
    profile_done(data, "take down", error);
}

static void profile_activated(GObject *source, GAsyncResult *result, gpointer data)
{
    GError *error = NULL;
    NMActiveConnection *active = nm_client_activate_connection_finish(NM_CLIENT(source), result, &error);
    if (active)
        g_object_unref(active);
    profile_done(data, "start", error);
}

static void profile_added(GObject *source, GAsyncResult *result, gpointer data)
{
    Service *service = data;
    GError *error = NULL;
    NMClient *client = NM_CLIENT(source);
    NMRemoteConnection *saved = nm_client_add_connection2_finish(client, result, NULL, &error);
    NMDevice *device = nm_client_get_device_by_iface(client, service->mobile_data->interface);
    if (!saved || !device) {
        profile_done(service, "set up", error);
    } else {
        nm_client_activate_connection_async(client, NM_CONNECTION(saved), device, NULL, NULL,
                                            profile_activated, service);
    }
    if (saved)
        g_object_unref(saved);
}

/* Not AddAndActivateConnection: NetworkManager has no such thing for cards it knows nothing about,
 * and a phone's modem is one of those. */
static void add_profile(Service *service, NMDevice *device)
{
    struct MobileData *mobile = service->mobile_data;
    NMConnection *connection = nm_simple_connection_new_clone(mobile->wanted);
    gboolean ethernet = NM_IS_DEVICE_ETHERNET(device);
    nm_connection_add_setting(connection, ethernet ? nm_setting_wired_new() : nm_setting_generic_new());
    g_object_set(nm_connection_get_setting_connection(connection), NM_SETTING_CONNECTION_TYPE,
                 ethernet ? NM_SETTING_WIRED_SETTING_NAME : NM_SETTING_GENERIC_SETTING_NAME, NULL);
    mobile->applied = g_strdup(mobile->link);
    mobile->busy = TRUE;
    nm_client_add_connection2(service->nm, nm_connection_to_dbus(connection, NM_CONNECTION_SERIALIZE_ALL),
        NM_SETTINGS_ADD_CONNECTION2_FLAG_IN_MEMORY, NULL, TRUE, NULL, profile_added, service);
    g_object_unref(connection);
}

static gboolean profile_in_use(NMClient *client)
{
    const GPtrArray *active = nm_client_get_active_connections(client);
    for (guint i = 0; active && i < active->len; ++i)
        if (!g_strcmp0(nm_active_connection_get_uuid(g_ptr_array_index((GPtrArray *) active, i)), PROFILE_UUID))
            return TRUE;
    return FALSE;
}

/* "retry" is for a new network card or a new NetworkManager: what failed before may work now. */
void refresh_mobile_profile(Service *service, gboolean retry)
{
    struct MobileData *mobile = service->mobile_data;
    if (!mobile || mobile->busy || !service->nm)
        return;
    if (!nm_client_get_nm_running(service->nm)) {
        g_clear_pointer(&mobile->applied, g_free);
        return;
    }
    NMDevice *device = mobile->link ? nm_client_get_device_by_iface(service->nm, mobile->interface) : NULL;
    NMRemoteConnection *saved = nm_client_get_connection_by_uuid(service->nm, PROFILE_UUID);
    if (g_strcmp0(mobile->applied, mobile->link) || (retry && device && !profile_in_use(service->nm)))
        g_clear_pointer(&mobile->applied, g_free);
    if (mobile->applied)
        return;
    if (saved) {
        mobile->busy = TRUE;
        nm_remote_connection_delete_async(saved, NULL, profile_deleted, service);
    } else if (device) {
        add_profile(service, device);
    }
}

static gboolean replace_text(char **field, const char *text)
{
    if (!g_strcmp0(*field, text ? text : ""))
        return FALSE;
    g_free(*field);
    *field = g_strdup(text ? text : "");
    return TRUE;
}

void update_mobile_data(Service *service, const char *state, const half_record *settings)
{
    struct MobileData *mobile = service->mobile_data;
    char *previous = g_strdup(mobile->state);
    int roaming = FALSE;
    half_record_get_boolean(settings, "roaming", &roaming);
    gboolean changed = replace_text(&mobile->state, state ? state : "unavailable");
    changed |= replace_text(&mobile->access_point, half_record_get_string(settings, "name"));
    changed |= replace_text(&mobile->user, half_record_get_string(settings, "user"));
    changed |= mobile->roaming != !!roaming;
    mobile->roaming = !!roaming;
    char *link = g_str_equal(mobile->state, "on") ? describe_link(settings) : NULL;
    if (g_strcmp0(link, mobile->link)) {
        g_clear_object(&mobile->wanted);
        if (link) {
            replace_text(&mobile->interface, half_record_get_string(settings, "interface"));
            mobile->wanted = profile(settings, mobile->interface);
        }
        g_free(mobile->link);
        mobile->link = link;
    } else {
        g_free(link);
    }
    refresh_mobile_profile(service, FALSE);
    plan_connecting(service, previous);
    g_free(previous);
    if (changed)
        emit_state(service);
}

gboolean is_mobile_device(Service *service, NMDevice *device)
{
    const char *interface = service->mobile_data ? service->mobile_data->interface : NULL;
    return interface && *interface && !g_strcmp0(nm_device_get_iface(device), interface);
}

static const char *state_name(const char *state)
{
    static const struct {
        const char *state;
        const char *name;
    } names[] = {
        {"off", "Off"}, {"no_access_point", "NoAccessPoint"}, {"waiting", "Waiting"},
        {"ready", "Connecting"}, {"connecting", "Connecting"}, {"on", "Connected"},
    };
    for (guint i = 0; i < G_N_ELEMENTS(names); ++i)
        if (!g_strcmp0(state, names[i].state))
            return names[i].name;
    return "Unavailable";
}

void add_mobile_data_state(Service *service, GVariantBuilder *state)
{
    const struct MobileData *mobile = service->mobile_data;
    g_variant_builder_add(state, "{sv}", "mobileDataState",
                          g_variant_new_string(state_name(mobile ? mobile->state : NULL)));
    g_variant_builder_add(state, "{sv}", "mobileDataRoaming",
                          g_variant_new_boolean(mobile && mobile->roaming));
}

static void answer(GDBusMethodInvocation *invocation, int result)
{
    if (result == HALF_OK)
        g_dbus_method_invocation_return_value(invocation, NULL);
    else if (result == HALF_ERROR_INVALID_ARGUMENT)
        return_error(invocation, BUS_NAME ".InvalidArgument", "This access point is not valid");
    else
        return_error(invocation, BUS_NAME ".Unavailable", "Mobile data is unavailable");
}

gboolean handle_mobile_data_method(Service *service, const char *method, GVariant *parameters,
                                   GDBusMethodInvocation *invocation)
{
    struct MobileData *mobile = service->mobile_data;
    gboolean enable = g_str_equal(method, "SetMobileDataEnabled");
    if (enable || g_str_equal(method, "SetMobileDataRoaming")) {
        half_property on = {"on", HALF_VALUE_BOOLEAN, NULL, 0, 0};
        gboolean value;
        g_variant_get(parameters, "(b)", &value);
        on.integer = value;
        start_over(service);
        answer(invocation, control_modem(service, enable ? "set_data" : "set_data_roaming", &on, 1));
        return TRUE;
    }
    if (g_str_equal(method, "SetAccessPoint")) {
        const char *name, *user, *password;
        g_variant_get(parameters, "(&s&s&s)", &name, &user, &password);
        const half_property access_point[] = {
            {"name", HALF_VALUE_STRING, name, 0, 0},
            {"user", HALF_VALUE_STRING, user, 0, 0},
            {"password", HALF_VALUE_STRING, password, 0, 0},
            {"protocol", HALF_VALUE_STRING, "dual", 0, 0},
        };
        start_over(service);
        answer(invocation, control_modem(service, "set_access_point", access_point, G_N_ELEMENTS(access_point)));
        return TRUE;
    }
    if (g_str_equal(method, "GetAccessPoint")) {
        g_dbus_method_invocation_return_value(invocation,
            g_variant_new("(ss)", mobile->access_point, mobile->user));
        return TRUE;
    }
    return FALSE;
}

void watch_mobile_data(Service *service)
{
    struct MobileData *mobile = g_new0(struct MobileData, 1);
    mobile->state = g_strdup("unavailable");
    mobile->access_point = g_strdup("");
    mobile->user = g_strdup("");
    service->mobile_data = mobile;
}
