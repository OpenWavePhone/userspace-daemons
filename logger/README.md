# Logger (OW-101)

Logger collects structured events from OpenWave system services. It has three parts:

| Part | Path | Role |
|---|---|---|
| `loggerd` | `/System/Services/loggerd` | Receives events, attaches trusted identity, stores them |
| `liblogger` | static library `openwave-logger`, header `openwave/logger.h` | Non-blocking producer API |
| `loggerctl` | `/System/Services/loggerctl` | Reads and filters the stored history |

## Producer API

```c
#include <openwave/logger.h>

openwave_log(OPENWAVE_LOG_INFO, "app.launch.exec", "Application process started",
             "LAUNCH", launch_id, "APP", app_id, "PROCESS", "1234", NULL);
```

- The call never blocks. It sends one datagram with `MSG_DONTWAIT` to `/run/openwave/logger/socket`.
- If Logger is stopped, crashed, or its receive queue is full, the event is dropped and counted. The next event that gets through carries the count as `producer_dropped`.
- If Logger is unreachable, `warning` and higher events are also written to the producer's stderr. That goes to the journal under the producer's unit.
- Accepted fields: `LAUNCH`, `APP`, `USER`, `STAGE`, `STATUS`, `DURATION_US`, `PROCESS`, and the message. Logger ignores other keys, including any attempt to set `SOURCE`, `PID`, `UID` or `CONTEXT`.
- Codes are lower case: `[a-z0-9._-]`, 1–64 characters.

## Identity

`loggerd` enables `SO_PASSCRED` and `SO_PASSSEC`, so the kernel supplies each sender's pid, uid and SELinux context. The `source` field is the SELinux domain with the `openwave_` prefix and `_t` suffix removed: `openwave_appd_t` becomes `appd`. A client cannot choose its own source.

Which domains may send at all is decided by SELinux. Today only `openwave_appd_t` may send. Applications (`openwave_app_t`) are blocked by a `neverallow`. Every new producer domain needs its own reviewed rule.

## Record schema (v1)

Each event is one line of JSON in `/var/log/openwave`:

| Field | Meaning |
|---|---|
| `v` | Schema version (`1`) |
| `boot` | Kernel boot ID |
| `seq` | Per-boot sequence number; continues across `loggerd` restarts |
| `mono_us` | `CLOCK_MONOTONIC` when stored |
| `wall` | UTC wall time when stored |
| `source`, `pid`, `uid`, `context` | Kernel-supplied identity |
| `severity` | `debug` `info` `notice` `warning` `error` `critical` |
| `code` | Event code |
| `launch` | Correlation ID: the LaunchID for launches, the transaction ID for package jobs |
| `app`, `user`, `stage`, `status`, `duration_us`, `process` | Optional, supplied by the producer |
| `producer_mono_us` | Producer's monotonic timestamp |
| `producer_dropped`, `rate_dropped`, `storage_lost` | Loss counters |
| `message` | Sanitised and redacted text |

Before storage, Logger replaces control characters, rejects identifier fields that are not plain tokens, and redacts values that follow words such as `password`, `token`, `secret`, `api_key`, `Bearer`, `Authorization` and `Cookie`.

## Bounds and failure behaviour

| Limit | Default | Option |
|---|---|---|
| Segment size | 1 MiB | `--segment-bytes` |
| Files kept, including `current.jsonl` | 4 (about 4 MiB in total) | `--segments` |
| Rate per source | 200 events/s, burst 1000; events over the limit are counted as `rate_dropped` | `--rate`, `--burst` |
| `fdatasync` interval | 1 s | `--sync-ms` |

- A crash can leave at most one partial line at the end of the file. On start, Logger seals it with a newline. `loggerctl` skips damaged lines and says how many it skipped.
- If the disk is full, Logger counts lost events and keeps running. When it can write again it records `logger.storage` with `storage_lost`.
- `loggerd` runs under `supervise-daemon` and is restarted after a crash. appd does not depend on it.

## Events emitted by appd

| Code | When |
|---|---|
| `app.launch.request` | Launch requested (`stage`: `handoff`, `direct` or `internal`) |
| `app.launch.commit` / `app.launch.cancel` / `app.launch.expired` | Compositor handoff outcome |
| `app.launch.gate` | Library permission asked (`asking`) and decided (`granted`, `denied` or `unavailable`) |
| `app.launch.sandbox` | Isolation and namespace ready; `duration_us` is the sandbox setup time |
| `app.launch.exec` | Process started; `duration_us` is the time since the request |
| `app.launch.activate` | Single-instance app re-activated |
| `app.launch.android` | Android activity requested |
| `app.launch.failed` | Any launch failure, with the reason |
| `app.instance.exit` | Process exited (`exited`, `stopped` or `crashed`); `duration_us` is its lifetime |
| `app.background.sleep` / `app.background.wake` | An application off the screen sleeps, or wakes up (`status`: `on-screen`, `finishing` or `refreshing`) |
| `app.background.memory` | How much memory a sleeping application has given back |
| `app.package.start` / `app.package.finish` | Install, update or remove transaction |

## Reading

`loggerctl` is root-only, like the log directory.

```sh
loggerctl                                  # this boot
loggerctl --boot all --source appd -n 50
loggerctl --severity warning --follow
loggerctl launch 3f2c                      # one launch, times relative to its first event
loggerctl --json --code app.package.
loggerctl status
```

## Diagnostic shell

`./run-openwave --diagnostics` starts a sandboxed shell, reached with `telnet 127.0.0.1 2323` from the same computer. Without that option none of its sockets exist. It has the BusyBox tools in `diagshell.applets`, `loggerctl`, and a `halfctl` that can only look:

```sh
halfctl status
halfctl devices
halfctl inspect modem
```

The shell has no access to D-Bus. Its `halfctl` sends one line to `/run/openwave/half-answer.sock`, which HALF provides, and shows the text that comes back. `stream` and anything that would change the hardware are refused. In an image without HALF, `halfctl` says that HALF does not answer and the rest of the shell works as usual.

## Tests

- `userspace/daemons/logger/tests/test-logger.sh` covers identity, forgery, validation, redaction, rotation, rate limits, outage, stall, crash tail, restart sequence, full disk and loggerctl.
- `userspace/daemons/logger/tests/test-diagbridge.sh` covers the way from the serial port to the diagnostic shell.
