#define _GNU_SOURCE
#include "openwave/logger.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    if (argc >= 3 && !strcmp(argv[1], "--flood")) {
        long count = strtol(argv[2], NULL, 10);
        const char *message = argc > 3 ? argv[3] : "flood";
        long sent = 0;
        int64_t start = openwave_log_monotonic_us();
        for (long i = 0; i < count; ++i)
            if (!openwave_log(OPENWAVE_LOG_DEBUG, "test.flood", message, "STAGE", "flood", NULL)) sent++;
        int64_t elapsed = openwave_log_monotonic_us() - start;
        printf("sent=%ld dropped=%llu elapsed_us=%lld\n", sent, (unsigned long long)openwave_log_dropped(), (long long)elapsed);
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "--raw")) { /* exactly these fields, without the library */
        struct sockaddr_un address = {.sun_family = AF_UNIX};
        snprintf(address.sun_path, sizeof(address.sun_path), "%s", getenv("OPENWAVE_LOGGER_SOCKET"));
        size_t length = strlen(argv[2]);
        int connection = socket(AF_UNIX, SOCK_DGRAM, 0);
        if (sendto(connection, argv[2], length, 0, (struct sockaddr *)&address, sizeof(address)) != (ssize_t)length) return 1;
        printf("%d\n", (int)getpid());
        return 0;
    }
    if (argc < 4 || (argc - 4) % 2) {
        fprintf(stderr, "Usage: logger_send SEVERITY CODE MESSAGE [KEY VALUE]...\n       logger_send --flood COUNT [MESSAGE]\n"
                        "       logger_send --raw FIELDS\n");
        return 2;
    }
    const char *keys[8] = {0}, *values[8] = {0};
    int pairs = (argc - 4) / 2;
    if (pairs > 8) pairs = 8;
    for (int i = 0; i < pairs; ++i) { keys[i] = argv[4 + 2 * i]; values[i] = argv[5 + 2 * i]; }
    int result = openwave_log((enum openwave_log_severity)atoi(argv[1]), argv[2], argv[3],
                              keys[0], values[0], keys[1], values[1], keys[2], values[2], keys[3], values[3],
                              keys[4], values[4], keys[5], values[5], keys[6], values[6], keys[7], values[7], NULL);
    printf("result=%d dropped=%llu\n", result, (unsigned long long)openwave_log_dropped());
    return 0;
}
