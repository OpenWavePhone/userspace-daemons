#include "appd.h"
#include <openwave/logger.h>
#include <stdio.h>

void appd_trace(int severity, const char *code, const char *launch, const char *app, const char *stage,
    const char *status, gint64 since, guint process, const char *message)
{
    char duration[32] = "", pid[16] = "";
    if (since > 0) snprintf(duration, sizeof duration, "%lld", (long long)(g_get_monotonic_time() - since));
    if (process) snprintf(pid, sizeof pid, "%u", process);
    openwave_log((enum openwave_log_severity)severity, code, message,
        "LAUNCH", launch ? launch : "", "APP", app ? app : "", "STAGE", stage ? stage : "",
        "STATUS", status ? status : "", "DURATION_US", since > 0 ? duration : "",
        "PROCESS", process ? pid : "", NULL);
}

void appd_trace_context(Manager *m, const char *launch, gint64 requested)
{
    g_free(m->launch_id);
    m->launch_id = launch ? g_strdup(launch) : NULL;
    m->launch_requested = launch ? requested : 0;
}
