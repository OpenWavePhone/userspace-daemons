#ifndef OPENWAVE_CONNECTIVITY_TELEPHONY_H
#define OPENWAVE_CONNECTIVITY_TELEPHONY_H

#include "cellular.h"
#include <OpenWave/half.h>

void watch_telephony(Service *service);
void set_telephony_enabled(Service *service, gboolean enabled);
int control_modem(Service *service, const char *operation, const half_property *arguments, size_t count);
void connect_mobile_data(Service *service);

#endif
