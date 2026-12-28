#ifndef OPENWAVE_CONNECTIVITY_MOBILE_DATA_H
#define OPENWAVE_CONNECTIVITY_MOBILE_DATA_H

#include "service.h"
#include <OpenWave/half.h>

void watch_mobile_data(Service *service);
void update_mobile_data(Service *service, const char *state, const half_record *settings);
void refresh_mobile_profile(Service *service, gboolean retry);
gboolean is_mobile_device(Service *service, NMDevice *device);
void add_mobile_data_state(Service *service, GVariantBuilder *state);
gboolean handle_mobile_data_method(Service *service, const char *method, GVariant *parameters,
                                   GDBusMethodInvocation *invocation);

#endif
