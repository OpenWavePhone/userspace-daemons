#!/bin/bash
# test-diagbridge.sh: the bridge between the serial port and the diagnostic shell, and what that shell may do
source "$(dirname "$0")/../../../../scripts/tests/checks.sh"
logger=$root/userspace/daemons/logger
busybox=${OPENWAVE_HOST_BUSYBOX:-/usr/bin/busybox}
build() # PROGRAM WORD...
{
    "${CC:-cc}" -std=gnu11 -O2 -Wall -Wextra -Werror -I "$logger" -I "$logger/include" "${@:2}" -o "$1"
}
build diagbridge "$logger/diagbridge.c"
build ends "$logger/tests/diagbridge.c" -lutil
./ends relay ./diagbridge > relay.txt 2> relay.log || true
grep -v '^PASS' relay.txt || true
passed=$((passed + $(grep -c '^PASS' relay.txt))) failures=$((failures + $(grep -c '^FAIL' relay.txt || true)))
check "the bridge was tested to the end" holds relay.txt "and so does a lot of output"

if [[ ! -f $busybox ]] || head -c 4096 "$busybox" | grep -aq ld-linux; then
    echo "skipped: the shell needs a busybox without shared libraries (OPENWAVE_HOST_BUSYBOX)"
    finish; exit
fi

# A system that is as small as possible, with two secrets
mkdir -p system/{bin,dev/pts,etc,proc,sys,tmp,var/log/openwave,System/Applications/com.openwave.files,Data}
touch system/dev/{null,zero,urandom,tty}
ln -s pts/ptmx system/dev/ptmx
cp "$busybox" system/bin/busybox
build system/bin/diagshell -static "$logger/diagshell.c"
build system/bin/halfctl -static "$logger/halfctl.c"
build system/bin/loggerctl -static '-DOPENWAVE_LOGGER_DIRECTORY="/var/log/openwave"' "$logger"/{loggerctl,record,query}.c
for applet in $(< "$logger/diagshell.applets"); do
    ln -s busybox "system/bin/$applet"
done
cp "$logger/diagshell.passwd" system/etc/passwd
printf '{"v":1,"boot":"%s","code":"%s"}\n' 01234567-89ab-cdef-0123-456789abcdef logged.now \
    ffffffff-ffff-ffff-ffff-ffffffffffff logged.before > system/var/log/openwave/current.jsonl
put system/System/Applications/com.openwave.files/private $'app-secret\n'
put system/Data/private $'data-secret\n'
program enter '
mount -t tmpfs tmpfs system/tmp
mount -t proc proc system/proc
for node in null zero urandom tty; do mount --bind /dev/$node system/dev/$node; done
mount -t devpts -o newinstance,ptmxmode=0666 devpts system/dev/pts
exec chroot system /bin/diagshell'

shell_pid=
open_shell()
{
    coproc SHELL_ENDS { OPENWAVE_BOOT_ID=0123456789abcdef0123456789abcdef exec ./ends connect \
        unshare --map-root-user --mount --pid --fork --kill-child ./enter 2> shell.log; }
    shell_pid=$SHELL_ENDS_PID
    exec {typed}>&"${SHELL_ENDS[1]}" {shown}<&"${SHELL_ENDS[0]}"
    eval "exec ${SHELL_ENDS[0]}<&- ${SHELL_ENDS[1]}>&-"
}
# ends: what the shell returns. Without an answer, it is stopped after 10 seconds.
ends()
{
    local code=0
    wait $shell_pid || code=$?
    shell_pid=
    exec {shown}<&-
    return $code
}
close_shell() { exec {typed}>&-; ends; }
waits_for() # TEXT: reads lines until there is one with TEXT
{
    local line
    while IFS= read -r -t 10 -u $shown line; do
        printf '%s\n' "$line"
        [[ $line != *"$1"* ]] || return 0
    done
    echo "$1 never came"
    return 1
}
# line COMMAND: types it, writes what appears to text, and returns what the command returned
line()
{
    local code
    printf '%s; echo "d""one:$?:end"\r' "$1" >&$typed
    waits_for ':end' > text || return 99
    until code=$(grep -aoE 'done:[0-9]+:end' text); do
        waits_for ':end' >> text || return 99
    done
    cat text
    code=${code#done:}
    return "${code%:end}"
}
shows() { line "$1" && holds text "$2"; } # COMMAND TEXT
returns() { local code=0; line "$2" || code=$?; ((code == $1)); } # CODE COMMAND

open_shell
check "ordinary commands" shows 'cd /bin && pwd && ls | head -3 && id -u' $'/bin\r'
check "files in /tmp, and the size of the screen" shows 'echo hello > /tmp/note && cat /tmp/note && stty size' $'24 80\r'
check "with their text" holds text $'hello\r'
check "loggerctl without /proc" shows 'loggerctl | cat' logged.now
check "shows only this start" lacks text logged.before
check "or all" shows 'loggerctl --boot all > /tmp/all && grep -c logged /tmp/all' $'2\r'
check "loggerctl status" shows 'loggerctl status' 'not visible here'

# halfctl asks HALF, and shows nothing that could confuse the terminal
printf 'HALF 1\n\033[31mred\007\n\0\0' > answer1
printf 'no such thing\n\0\002' > answer2
printf 'half an ans' > answer3
./ends answer system/var/half.sock answer1 answer2 answer3 > asked &
half=$!
until [[ -s asked ]]; do sleep 0.01; done
check "halfctl" shows 'halfctl inspect audio' $'HALF 1\r'
check "without control characters" holds text $'?[31mred?\r'
check "halfctl returns what HALF says" returns 2 'halfctl stream'
check "a broken answer" shows 'halfctl status | cat; halfctl; true' 'not complete'
wait $half
check "halfctl sends only these words" same "$(tail -n +2 asked)" $'inspect audio\nstream\nstatus'
rm system/var/half.sock
check "without HALF" returns 1 'halfctl status'
check "it says so" holds text 'HALF does not answer'
for words in '' 'a b c' '"$(printf '"'status\\nstream'"')"' '$(printf %70s x | tr " " x)'; do
    check "halfctl $words" returns 2 "halfctl $words"
    check "halfctl $words: only to look" holds text 'This shell can only look'
done

hidden() { ! line "$1" && lacks text -secret && ! grep -aq 'done:99:end' text; }
for command in 'ls /proc' 'cat /proc/version' 'cat /proc/self/status' 'ls /sys' 'cat /proc/sys/kernel/random/boot_id' \
    'ls /System/Applications' 'cat /System/Applications/com.openwave.files/private' 'cat /Data/private' 'ls /Data' 'ls /' \
    'cat /proc/self/root/Data/private' 'ln -s /Data/private /tmp/link && cat /tmp/link' 'cp /Data/private /tmp/copy' \
    'echo x > /var/log/openwave/current.jsonl' 'cp /bin/busybox /tmp/sh && /tmp/sh -c true'; do
    check "no $command" hidden "$command"
done

printf 'echo began; sleep 60\r' >&$typed
check "a long command" waits_for $'began\r'
sleep 0.3
printf '\003' >&$typed
check "stops with Ctrl+C" line 'echo back'
printf 'exit\r' >&$typed
check "exit ends the shell" ends
exec {typed}>&-

open_shell
printf 'echo began; sleep 60\r' >&$typed
check "another shell" waits_for $'began\r'
check "ends with the connection" close_shell
finish
