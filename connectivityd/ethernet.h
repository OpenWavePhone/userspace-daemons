#ifndef OPENWAVE_CONNECTIVITY_ETHERNET_H
#define OPENWAVE_CONNECTIVITY_ETHERNET_H

#include "service.h"

NMDeviceEthernet *ethernet_device(Service *service);
const char *ethernet_state_name(NMDeviceEthernet *device);
const char *primary_connection_name(Service *service);
void add_ethernet_state(Service *service, GVariantBuilder *state);

#endif
