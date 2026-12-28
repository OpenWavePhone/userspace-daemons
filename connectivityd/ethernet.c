#include "ethernet.h"
#include "mobile_data.h"

static gboolean usable_ethernet(NMDevice *device)
{
    return NM_IS_DEVICE_ETHERNET(device) && !nm_device_is_software(device) &&
           nm_device_get_state(device) != NM_DEVICE_STATE_UNMANAGED;
}

static int ethernet_rank(NMDevice *device)
{
    switch (nm_device_get_state(device)) {
    case NM_DEVICE_STATE_ACTIVATED:
        return 3;
    case NM_DEVICE_STATE_PREPARE:
    case NM_DEVICE_STATE_CONFIG:
    case NM_DEVICE_STATE_NEED_AUTH:
    case NM_DEVICE_STATE_IP_CONFIG:
    case NM_DEVICE_STATE_IP_CHECK:
    case NM_DEVICE_STATE_SECONDARIES:
        return 2;
    default:
        return nm_device_ethernet_get_carrier(NM_DEVICE_ETHERNET(device)) ? 1 : 0;
    }
}

NMDeviceEthernet *ethernet_device(Service *service)
{
    if (!service->nm)
        return NULL;
    const GPtrArray *devices = nm_client_get_devices(service->nm);
    NMDevice *best = NULL;
    int best_rank = -1;
    for (guint i = 0; devices && i < devices->len; ++i) {
        NMDevice *device = g_ptr_array_index((GPtrArray *) devices, i);
        if (!usable_ethernet(device) || is_mobile_device(service, device))
            continue;
        int rank = ethernet_rank(device);
        if (rank > best_rank) {
            best = device;
            best_rank = rank;
        }
    }
    return best ? NM_DEVICE_ETHERNET(best) : NULL;
}

const char *ethernet_state_name(NMDeviceEthernet *device)
{
    if (!device)
        return "Unavailable";
    switch (ethernet_rank(NM_DEVICE(device))) {
    case 3:
        return "Connected";
    case 2:
        return "Connecting";
    case 1:
        return "Disconnected";
    default:
        return "NoCable";
    }
}

const char *primary_connection_name(Service *service)
{
    if (!service->nm || !nm_client_get_nm_running(service->nm))
        return "";
    NMActiveConnection *primary = nm_client_get_primary_connection(service->nm);
    const GPtrArray *devices = primary ? nm_active_connection_get_devices(primary) : NULL;
    if (!devices || !devices->len)
        return "";
    NMDevice *device = g_ptr_array_index((GPtrArray *) devices, 0);
    if (is_mobile_device(service, device))
        return "cellular";
    if (NM_IS_DEVICE_ETHERNET(device))
        return "ethernet";
    if (NM_IS_DEVICE_WIFI(device))
        return "wifi";
    return "other";
}

void add_ethernet_state(Service *service, GVariantBuilder *state)
{
    NMDeviceEthernet *device = ethernet_device(service);
    const char *ipv4 = "";
    const char *gateway = "";
    GVariantBuilder dns;
    g_variant_builder_init(&dns, G_VARIANT_TYPE("as"));
    guint32 speed = 0;
    if (device && nm_device_get_state(NM_DEVICE(device)) == NM_DEVICE_STATE_ACTIVATED) {
        speed = nm_device_ethernet_get_speed(device);
        NMIPConfig *config = nm_device_get_ip4_config(NM_DEVICE(device));
        if (config) {
            GPtrArray *addresses = nm_ip_config_get_addresses(config);
            if (addresses && addresses->len)
                ipv4 = nm_ip_address_get_address(g_ptr_array_index(addresses, 0));
            if (nm_ip_config_get_gateway(config))
                gateway = nm_ip_config_get_gateway(config);
            const char *const *servers = nm_ip_config_get_nameservers(config);
            for (guint i = 0; servers && servers[i]; ++i)
                g_variant_builder_add(&dns, "s", servers[i]);
        }
    }
    g_variant_builder_add(state, "{sv}", "ethernetDeviceAvailable", g_variant_new_boolean(device != NULL));
    g_variant_builder_add(state, "{sv}", "ethernetState", g_variant_new_string(ethernet_state_name(device)));
    g_variant_builder_add(state, "{sv}", "ethernetInterface",
                          g_variant_new_string(device ? nm_device_get_iface(NM_DEVICE(device)) ?: "" : ""));
    g_variant_builder_add(state, "{sv}", "ethernetSpeed", g_variant_new_uint32(speed));
    g_variant_builder_add(state, "{sv}", "ethernetIpv4Address", g_variant_new_string(ipv4));
    g_variant_builder_add(state, "{sv}", "ethernetGateway", g_variant_new_string(gateway));
    g_variant_builder_add(state, "{sv}", "ethernetDnsServers", g_variant_builder_end(&dns));
    g_variant_builder_add(state, "{sv}", "primaryConnection", g_variant_new_string(primary_connection_name(service)));
}
