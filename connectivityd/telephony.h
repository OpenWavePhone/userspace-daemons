#ifndef OPENWAVE_CONNECTIVITY_TELEPHONY_H
#define OPENWAVE_CONNECTIVITY_TELEPHONY_H

#include "cellular.h"

void watch_telephony(Service *service);
void set_telephony_enabled(Service *service, gboolean enabled);

#endif
