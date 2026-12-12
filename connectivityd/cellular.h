#ifndef OPENWAVE_CONNECTIVITY_CELLULAR_H
#define OPENWAVE_CONNECTIVITY_CELLULAR_H

#include "service.h"

void watch_cellular(Service *service);
void add_cellular_state(Service *service, GVariantBuilder *state);
const char *cellular_number(Service *service);
void set_cellular_enabled(Service *service, gboolean enabled);

#endif
