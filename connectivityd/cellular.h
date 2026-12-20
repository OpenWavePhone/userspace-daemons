#ifndef OPENWAVE_CONNECTIVITY_CELLULAR_H
#define OPENWAVE_CONNECTIVITY_CELLULAR_H

#include "service.h"

typedef struct {
    gboolean modem;
    gboolean sim;
    guint32 strength;
    char *carrier;
    char *number;
} CellularReading;

void watch_cellular(Service *service);
void add_cellular_state(Service *service, GVariantBuilder *state);
const char *cellular_number(Service *service);
void set_cellular_enabled(Service *service, gboolean enabled);
void clear_cellular_reading(CellularReading *reading);
void report_telephony(Service *service, CellularReading *reading);

#endif
