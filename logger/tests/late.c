/* late.c: logs before loggerd runs, waits for it and logs again. Returns 0 if that one arrived. */
#include "openwave/logger.h"

#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void)
{
    struct stat st;
    for (int i = 0; i < 7; ++i) openwave_log(OPENWAVE_LOG_INFO, "test.lost", "x", NULL);
    for (int i = 0; i < 500 && stat(getenv("OPENWAVE_LOGGER_SOCKET"), &st); ++i) usleep(10000);
    return openwave_log(OPENWAVE_LOG_INFO, "test.recovered", "back", NULL) ? 1 : 0;
}
