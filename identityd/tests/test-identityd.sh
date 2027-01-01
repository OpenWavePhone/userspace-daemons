#!/bin/bash
# test-identityd.sh: identityd writes down which process a service is, and only for the service itself
source "$(dirname "$0")/../../../../scripts/tests/checks.sh"
identityd=$root/userspace/daemons/identityd
# The programs of other shells are outside of the folder with the services, which is $work.
elsewhere=$(mktemp -d)
defines=("-DOPENWAVE_RUNTIME_DIR=\"$work/run\"" "-DOPENWAVE_PROC_DIR=\"$work/proc\"" "-DOPENWAVE_OWNER_UID=$UID"
    "-DOPENWAVE_SOCKET_PATH=\"$work/identity.sock\"" "-DOPENWAVE_ROOT_SERVICE_UID=$UID" "-DOPENWAVE_OCEAN_UID=$UID"
    "-DOPENWAVE_CLIENT_EXECUTABLE=\"$work/client\"" -DOPENWAVE_IDLE_MILLISECONDS=3000 "-DOPENWAVE_SERVICES_DIR=\"$work\""
    "-DOPENWAVE_IDENTITY_DIR=\"$work/identity.d\"" "-DOPENWAVE_PROGRAMS_DIR=\"$elsewhere/usr\""
    "-DOPENWAVE_OCEAN_EXECUTABLE=\"$work/ocean-launcher\"")
"${CC:-cc}" -Wall -Werror "${defines[@]}" -o identityd "$identityd"/{identityd,services}.c
"${CC:-cc}" -Wall -Werror "${defines[@]}" -o client "$identityd"/{register-service-identity,services}.c
mkfifo go
daemon=
trap 'stop; rm -rf "$work" "$elsewhere"' EXIT
promptd=$work/com.openwave.promptd/bin/promptd
put "$promptd"

stop() { stop_program $daemon; }
# begin: a new service without records. Like systemd, systemd-socket-activate starts it with the first connection.
begin()
{
    stop
    rm -rf run proc identity.d identity.sock
    mkdir -m 755 run
    mkdir proc
    systemd-socket-activate --listen="$work/identity.sock" ./identityd 2> /dev/null &
    daemon=$!
    until [[ -S identity.sock ]]; do sleep 0.01; done
    service=40001
}
process() # PID CGROUP UID PROGRAM: what identityd sees of a process
{
    mkdir -p "proc/$1"
    echo "0::$2" > "proc/$1/cgroup"
    printf 'Name:\tx\nUid:\t%s\t%s\t%s\t%s\n' "$3" "$3" "$3" "$3" > "proc/$1/status"
    echo "$1 (x) S 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 777" > "proc/$1/stat"
    ln -sfn "$4" "proc/$1/exe"
}
# register CGROUP PROGRAM WORD...: what the unit of a service runs, with $service as its main process
register()
{
    local pid
    (read -r < go; exec env -i "PATH=$PATH" "MAINPID=$service" ./client "${@:3}") &
    pid=$!
    process $pid "$1" $UID "$work/client"
    process "$service" "${in_cgroup:-$1}" "${as_uid:-$UID}" "$2"
    echo > go
    wait $pid
}
record() { cat "run/$1.pid.identity"; }
registered() { same "$(record "$1")" "$service $UID 777"; }
unregistered() { absent "run/$1.pid.identity"; }

user=/user.slice/user-$UID.slice/user@$UID.service/app.slice/com.openwave.promptd.service
begin
check "a service registers" register $user "$promptd" promptd
check "its process" registered promptd
check "for everybody to read" same "$(stat -c %a run/promptd.pid.identity)" 644
check "and takes that back" register $user "$promptd" --invalidate promptd
check "without a trace" unregistered promptd

begin
check "a service in another unit" not register /user.slice/other.service "$promptd" promptd
in_cgroup=$user check "a caller in another unit" not register /user.slice/other.service "$promptd" promptd
in_cgroup=/system.slice/evil.service check "a process in another unit" not register $user "$promptd" promptd
put other
check "another program" not register $user "$work/other" promptd
as_uid=$((UID + 1)) check "another user" not register $user "$promptd" promptd
check "a service that nobody knows" not register /system.slice/com.openwave.promptd.service "$promptd" nonexistent
check "no main process" not env -u MAINPID ./client promptd
check "none of them gets a record" unregistered promptd

# A service that brings its own description: describe NAME [KEY=VALUE...]. With "KEY=" that line is missing.
describe()
{
    local -A lines=([record]=$1.pid [unit]=com.openwave.$1.service [executable]=$work/com.openwave.$1/bin/$1d [uid]=$UID [scope]=system)
    local word key
    put "${lines[executable]}"
    for word in "${@:2}"; do
        lines[${word%%=*}]=${word#*=}
    done
    mkdir -p -m 755 identity.d
    for key in record unit executable uid scope; do
        [[ -z ${lines[$key]} ]] || echo "$key=${lines[$key]}"
    done > "identity.d/$1.identity"
    chmod "${rights:-644}" "identity.d/$1.identity"
}
half=/system.slice/com.openwave.half.service halfd=$work/com.openwave.half/bin/halfd
begin
describe half
check "a service with a description" register $half "$halfd" half
check "registers too" registered half
check "and takes it back" register $half "$halfd" --invalidate half
check "without a trace" unregistered half
check "but not in another unit" not register /system.slice/other.service "$halfd" half
check "or with another program" not register $half "$promptd" half
check "so there is no record" unregistered half
describe promptd
check "a description can't replace a service of the system" \
    not register /system.slice/com.openwave.promptd.service "$work/com.openwave.promptd/bin/promptdd" promptd

# In each of these, only the description is wrong: the service and its caller are what it says.
unsafe() # TEXT WORD...
{
    local unit=$half program=$halfd word
    begin
    describe half "${@:2}"
    for word in "${@:2}"; do
        case $word in
        executable=*) program=${word#*=} ;;
        unit=*) unit=/system.slice/${word#*=} ;;
        esac
    done
    check "$1" not register "$unit" "$program" half
    check "$1: no record" unregistered half
}
rights=664 unsafe "a description that a group can write"
put "$elsewhere/program"
unsafe "a program outside of the services" "executable=$elsewhere/program"
unsafe "a way out of the folder" "executable=$work/../${elsewhere##*/}/program"
unsafe "a unit without an ending" unit=evil
unsafe "a record in another folder" record=../x.pid
unsafe "no scope" scope=
unsafe "no user" uid=

# Ocean and other shells share one record
ocean=/system.slice/openwave-ocean.service other=/system.slice/other-shell.service
shell=$elsewhere/usr/bin/other-shell
put "$work/ocean-launcher"
put "$shell"
describe_shell() { describe other record=shell.pid unit=other-shell.service "executable=${1:-$shell}"; }
begin
describe_shell
for turn in "ocean $ocean $work/ocean-launcher" "other $other $shell"; do
    read -r name unit program <<< "$turn"
    check "$name registers" register "$unit" "$program" "$name"
    check "$name is the shell" registered shell
    check "$name takes that back" register "$unit" "$program" --invalidate "$name"
    check "$name isn't the shell any more" unregistered shell
done

begin
describe_shell
check "the first shell" register $ocean "$work/ocean-launcher" ocean
first=$(record shell)
service=40002
check "a second one" not register $other "$shell" other
check "can't remove the first" not register $other "$shell" --invalidate other
check "which stays" same "$(record shell)" "$first"
check "the same one may start again" register $ocean "$work/ocean-launcher" ocean
check "with a new process" registered shell
rm proc/40002/stat
service=40003
check "when it is gone, the second may come" register $other "$shell" other
check "and has the record" registered shell

begin
describe other "executable=$shell"
check "a service among the ordinary programs" not register /system.slice/com.openwave.other.service "$shell" other
check "has no record" unregistered other
put "$elsewhere/home/other-shell"
for program in "$elsewhere/home/other-shell" "$elsewhere/usr/../home/other-shell"; do
    describe_shell "$program"
    check "a shell in ${program#"$elsewhere"/}" not register $other "$program" other
done
check "isn't the shell" unregistered shell
finish
