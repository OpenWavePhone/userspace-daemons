#!/bin/bash
# test-logger.sh: loggerd, loggerctl and the library that services log with
source "$(dirname "$0")/../../../../scripts/tests/checks.sh"
logger=$root/userspace/daemons/logger
build() # PROGRAM SOURCE...
{
    "${CC:-cc}" -std=gnu11 -O2 -Wall -Wextra -Werror -I "$logger/include" -I "$logger" "${@:2}" -o "$1"
}
build loggerd "$logger"/{loggerd,record,liblogger}.c
build loggerctl "$logger"/{loggerctl,record,query}.c
build logger_send "$logger"/{tests/logger_send,liblogger}.c
build late "$logger"/{tests/late,liblogger}.c
export OPENWAVE_LOGGER_SOCKET=$work/run/socket
daemon=
trap 'stop; rm -rf "$work"' EXIT

stop()
{
    kill -CONT $daemon 2> /dev/null || true
    stop_program $daemon
}
begin() { stop; rm -rf run log state; mkdir run state; } # with an empty log
start() # [OPTION...]
{
    ./loggerd --socket run/socket --directory log --sync-ms 10 --kmsg none --state state "$@" 2> errors.log &
    daemon=$!
    for ((i = 0; i < 500; i++)); do
        [[ ! -S run/socket ]] || return 0
        sleep 0.01
    done
    echo "loggerd doesn't start"; cat errors.log; exit 1
}
send() { ./logger_send "$@"; }
ctl() { ./loggerctl --directory log "$@"; }

records() { find log -name 'segment-*.jsonl' | sort | xargs -r cat; cat log/current.jsonl; }
# log CONDITION: what jq says about the list of all records. A line that is damaged doesn't count.
log() { records | jq -R 'fromjson?' | jq -es "$1"; }
event() { log "[.[] | select(.code == \"$1\")] | first | $2"; } # CODE CONDITION
arrives() # CONDITION
{
    for ((i = 0; i < 250; i++)); do
        ! log "$1" > /dev/null 2>&1 || return 0
        sleep 0.02
    done
    echo "this never became true: $1"; records | tail -n 5
    return 1
}
arrived() { arrives "any(.code == \"$1\")"; }

# An event and who sent it
begin; start
send 1 app.launch.request "Launch requested" LAUNCH abc123 APP com.example.app STAGE request DURATION_US 1500 > sent
check "an event arrives" arrived app.launch.request
check "with its fields" event app.launch.request \
    '.v == 1 and .launch == "abc123" and .app == "com.example.app" and .duration_us == 1500 and .severity == "info" and has("producer_mono_us")'
check "and its sender" event app.launch.request ".source == \"uid-$UID\" and .uid == $UID"
check "and this boot" event app.launch.request ".boot == \"$(< /proc/sys/kernel/random/boot_id)\""
check "after the start of the service" log '[.[] | select(.code == "logger.start")][0].seq < [.[] | select(.code == "app.launch.request")][0].seq'

begin; start
pid=$(send --raw $'CODE=test.forged\nSOURCE=appd\nPID=1\nUID=0\nCONTEXT=system_u:system_r:openwave_appd_t:s0\nMESSAGE=forged\n')
check "a forged event" arrived test.forged
check "has its real sender" event test.forged ".source == \"uid-$UID\" and .uid == $UID and .pid == $pid and (has(\"context\") | not)"

begin; start
send --raw $'CODE=Bad Code\nMESSAGE=x\n' > sent
send --raw $'MESSAGE=no code\n' > sent
send --raw $'CODE=test.valid\nAPP=../../etc\nLAUNCH=a b\nMESSAGE=line\001break\n' > sent
check "a valid event" arrived test.valid
check "no others" log 'all(.code | IN("logger.start", "test.valid"))'
check "no bad fields" event test.valid '(has("app") or has("launch") | not) and .message == "line break"'

begin; start
send 3 test.redact 'login password=hunter2 token: abc123 api_key="k-99" kept=visible Authorization: Bearer xyz.secret' > sent
send 3 test.cookie 'request cookie=session-id; theme=dark' > sent
send 3 test.plain 'Tokens are fine and secrets remain unnamed' > sent
check "messages with secrets" arrived test.plain
check "lose them" event test.redact '.message | test("hunter2|abc123|xyz.secret|k-99") | not'
check "and nothing else" event test.redact '.message | contains("password=[redacted]") and contains("kept=visible")'
check "cookies too" event test.cookie '.message | contains("session-id") | not'
check "a message without secrets stays" event test.plain '.message == "Tokens are fine and secrets remain unnamed"'

# Limits
begin; start --segment-bytes 16384 --segments 3
for turn in 1 2 3 4; do
    send --flood 150 "$(printf 'x%.0s' {1..200})" > sent
    sleep 0.2
done
sleep 0.3
segments=(log/segment-*.jsonl)
check "one or two old segments stay" test ${#segments[@]} -ge 1 -a ${#segments[@]} -le 2
check "and little space is used" test "$(cat log/* | wc -c)" -le $((3 * 16384))
check "without a gap in the numbers" log 'map(.seq) | . == [range(.[0]; .[0] + length)]'

begin; start --rate 10 --burst 20
send --flood 300 > sent
sleep 0.5
send 1 test.after "after flood" > sent
check "after a flood" arrived test.after
check "only some of it is kept" log 'map(select(.code == "test.flood")) | length <= 30'
check "and the rest counted" event test.after '.rate_dropped > 200'

# Nobody waits for the logger
fields() { sent=; dropped=; elapsed_us=; read -r "$@" <<< "$(tr ' ' '\n' < sent | cut -d= -f2 | paste -sd' ')"; }
begin
send --flood 2000 > sent
fields sent dropped elapsed_us
check "without loggerd nothing is sent" same "$sent $dropped" "0 2000"
check "and it is quick" test "$elapsed_us" -lt 500000
start
kill -STOP $daemon
check "loggerd hangs" timeout 10 ./logger_send --flood 20000 "$(printf 'y%.0s' {1..300})"
cp said sent
kill -CONT $daemon
fields sent dropped elapsed_us
check "events are dropped" test "$dropped" -gt 0
check "and that is quick" test "$elapsed_us" -lt 2000000

begin
./late & client=$!
sleep 0.2
start
check "a program that was there first gets through" wait $client
check "its later event" arrived test.recovered
check "says how many were lost" event test.recovered '.producer_dropped == 7'
check "and they stay lost" log 'all(.code != "test.lost")'

# Restarts
begin; start
send 1 test.one one > sent
check "before a restart" arrived test.one
stop; start
send 1 test.two two > sent
check "after it" arrived test.two
check "the log goes on" log 'map(.code) == ["logger.start", "test.one", "logger.stop", "logger.start", "test.two"] and map(.seq) == [1, 2, 3, 4, 5]'

begin
mkdir -m 700 log
printf '%s\n%s' '{"v":1,"boot":"x","seq":1,"code":"test.whole"}' '{"v":1,"bo' > log/current.jsonl
start
send 1 test.after_crash ok > sent
check "after a crash" arrived test.after_crash
check "the damaged line is alone" same "$(sed -n 2p log/current.jsonl)" '{"v":1,"bo'
ctl --boot all > shown 2> warnings
check "loggerctl shows the rest" holds shown test.after_crash
check "and mentions the line" holds warnings "skipped 1 damaged line"

# loggerctl
begin; start
send 1 app.launch.request requested LAUNCH aaaa1111 APP com.one > sent
send 1 app.launch.exec started LAUNCH aaaa1111 APP com.one PROCESS 42 > sent
send 4 app.launch.failed denied LAUNCH bbbb2222 APP com.two > sent
check "three events" arrives 'map(select(.code | startswith("app."))) | length == 3'
check "loggerctl launch" ctl launch aaaa1111
ctl launch aaaa1111 > shown
check "shows two of them" same "$(wc -l < shown)" 2
check "with the time" same "$(head -c 14 shown)" "+      0.0 ms "
check "and the process" says "process=42" tail -n 1 shown
check "errors only" same "$(ctl --severity error --json | jq -r .code)" app.launch.failed
check "the last one" says app.launch.failed ctl -n 1 --code app.
check "alone" same "$(ctl -n 1 --code app. | wc -l)" 1
check "the status" says present ctl status

# What the kernel says
denial() # NUMBER
{
    echo "6,$1,2810640,-;audit: type=1400 audit(1796042086.239:3): avc:  denied  { create } for  pid=812 comm=\"bluetoothd\" \
scontext=system_u:system_r:openwave_bluetooth_t:s0 tcontext=system_u:system_r:openwave_bluetooth_t:s0 tclass=bluetooth_socket permissive=0"
}
kernel() { log "map(select(.source == \"kernel\")) | $1"; }
begin
rm -f kmsg; mkfifo kmsg
start --kmsg kmsg
exec 5> kmsg
{
    denial 10
    echo '6,11,2810700,-;unrelated driver chatter'
    echo ' SUBSYSTEM=usb'
    echo '6,12,2810800,-;wireplumber[1390]: segfault at 0 ip 0000 sp 0000 error 4'
    echo '6,13,2810900,-;audit: type=1400 audit(1.2:4): avc:  denied  { search } for  pid=1397 comm="wireplumber" name="Data" dev="vda" ino=14 scontext=system_u:system_r:openwave_wireplumber_t:s0 tcontext=system_u:object_r:openwave_user_data_t:s0 tclass=dir permissive=1'
} >&5
check "three events of the kernel" arrives 'map(select(.source == "kernel")) | length == 3'
check "a denial" kernel '.[0] | [.code, .severity, .stage, .status, .process] == ["selinux.denied", "warning", "bluetooth", "bluetooth_socket", 812]'
check "in words" kernel '.[0].message == "bluetoothd [bluetooth] was denied { create } on bluetooth_socket, target bluetooth"'
check "a crash" kernel '.[1].code == "process.crash" and (.[1].message | contains("wireplumber[1390]: segfault"))'
check "a denial that isn't enforced" kernel \
    '.[2].code == "selinux.permissive" and .[2].message == "wireplumber [wireplumber] would be denied { search } on dir \"Data\", target user-data"'
stop; start --kmsg kmsg
{ denial 10; denial 14; } >&5
check "after a restart a new one" arrives 'map(select(.source == "kernel")) | length >= 4'
sleep 0.3
check "and not the old one again" kernel 'length == 4'
exec 5>&-
check "loggerctl shows them" says 'bluetoothd [bluetooth] was denied { create } on bluetooth_socket' ctl --source kernel --code selinux.denied

# A full disk
if ! unshare -rm true 2> /dev/null; then
    echo "skipped: a full disk needs user namespaces"
    finish; exit
fi
begin
mkdir tiny
full_disk()
{
    unshare -rm bash -ec '
        mount -t tmpfs -o size=64k none tiny
        ./loggerd --socket run/socket --directory tiny/log --sync-ms 10 2> errors.log & daemon=$!
        until [ -S run/socket ]; do sleep 0.01; done
        dd if=/dev/zero of=tiny/filler bs=4k count=100 2> /dev/null || true
        ./logger_send --flood 50 "$(printf "z%.0s" {1..300})"
        sleep 0.2
        ./logger_send 1 test.while_full full
        sleep 0.2
        rm tiny/filler
        ./logger_send 1 test.after_full recovered
        sleep 0.3
        kill $daemon; wait $daemon || true
        mkdir log
        cat tiny/log/*.jsonl > log/current.jsonl'
}
check "a full disk" full_disk
check "is only a break" log 'any(.code == "test.after_full")'
check "that is counted" event logger.storage '.storage_lost > 0'
check "and reported" holds errors.log "cannot store events"
finish
