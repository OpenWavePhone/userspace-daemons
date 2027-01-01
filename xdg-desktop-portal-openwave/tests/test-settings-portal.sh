#!/bin/bash
# test-settings-portal.sh PROGRAM: the settings that other desktops' applications ask for, on a private bus. PROGRAM is the built
# portal. It can have the loader and its words in front, when this computer doesn't start it directly.
source "$(dirname "$0")/../../../../scripts/tests/checks.sh"
source "$root/scripts/tests/target.sh"
source "$root/scripts/tests/bus.sh"
(($# > 0)) || { echo "Usage: test-settings-portal.sh [LOADER WORD...] PROGRAM"; exit 2; }
program=("$@" --preferences "$work/new/config/settings.ini" --interfaces "$root/userspace/dbus/interfaces")
portal=
trap 'stop_program $portal; stop_bus; rm -rf "$work"' EXIT
start_bus
start_client
connect application > /dev/null

path=/org/freedesktop/portal/desktop appearance=org.freedesktop.appearance desktop=org.gnome.desktop.interface
public() { service=org.freedesktop.portal.Desktop interface=org.freedesktop.portal.Settings; }
backend() { service=org.freedesktop.impl.portal.desktop.openwave interface=org.freedesktop.impl.portal.Settings; }
start() # [WORD...]
{
    DBUS_SESSION_BUS_ADDRESS=$bus_address "${program[@]}" "$@" >> portal.log 2>&1 &
    portal=$!
    until_true owned application "$service" > /dev/null || { cat portal.log; exit 1; }
}
write() # REDUCE-MOTION LARGE-TEXT
{
    put new/config/settings.new "[accessibility]
reduceMotion=$1
largeText=$2
[device]
name=PRIVATE DEVICE
password=PRIVATE SECRET
"
    mv new/config/settings.new new/config/settings.ini
}
value() { answers "($3,)" application "$1" '(ss)' "('${2% *}', '${2#* }')"; } # METHOD "GROUP KEY" VALUE
has() { call application ReadAll '(as)' '([],)' && for part in "$@"; do [[ $reply == *"$part"* ]] || { echo "without $part"; return 1; }; done; }
groups() { call application ReadAll '(as)' "($2,)" && same "$(grep -o "'org\.[a-z.]*': {" <<< "$reply" | wc -l)" "$1"; } # COUNT PATTERNS
property() { ask call application $service $path org.freedesktop.DBus.Properties "$@"; }

backend
start
check "one program has both names" owned application org.freedesktop.portal.Desktop
for side in public backend; do
    $side
    check "$side: the version" property Get '(ss)' "('$interface', 'version')"
    check "$side: is 2" same "$reply" "(<uint32 2>,)"
    check "$side: everything" groups 2 "@as []"
    check "$side: nothing special first" has "'$appearance': {'color-scheme': <uint32 0>, 'contrast': <uint32 0>, 'reduced-motion': <uint32 0>}" \
        "'font-name': <'Source Sans Pro'>" "'enable-animations': <true>"
    while read -r count patterns; do
        check "$side: $patterns" groups "$count" "$patterns"
    done <<END
2 ['']
2 ['org.*']
1 ['org.gnome.*']
1 ['$appearance']
0 ['org.']
0 ['missing']
0 ['org*']
2 ['missing', '']
END
    check "$side: another group" denied NotFound application Read '(ss)' "('missing', 'color-scheme')"
    check "$side: another key" denied NotFound application Read '(ss)' "('$appearance', 'password')"
    check "$side: one word" denied InvalidArgs application Read '(s)' "('$appearance',)"
    check "$side: nothing can be set" not property Set '(ssv)' "('$interface', 'version', <uint32 99>)"
    check "$side: and says so" same "${reply%%: *}" org.freedesktop.DBus.Error.InvalidArgs
done
public
check "the old way has the value in two variants" value Read "$appearance color-scheme" "<<uint32 0>>"
check "the new way in one" value ReadOne "$appearance color-scheme" "<uint32 0>"
backend
check "and the backend, too" value Read "$appearance color-scheme" "<uint32 0>"

# Changes
for side in public backend; do
    $side
    connect $side > /dev/null
    ask listen $side $service $path $interface SettingChanged > /dev/null
done
heard() { ask heard public && [[ $reply == "$1 "* ]] && ask heard backend && [[ $reply == "$1 "* ]]; } # COUNT
write true true
check "three settings change" until_true heard 3
for side in public backend; do
    $side
    check "$side: they are there" has "'reduced-motion': <uint32 1>" "'enable-animations': <false>" "'text-scaling-factor': <1.2"
    check "$side: and nothing private" not grep -q PRIVATE <<< "$reply"
done
write true true
sleep 0.3
check "the same again changes nothing" heard 3
echo '[malformed' > new/config/settings.ini
sleep 0.3
public
check "a broken file changes nothing" value ReadOne "$appearance reduced-motion" "<uint32 1>"
rm new/config/settings.ini
check "without a file it is as before" until_true heard 6
write true false
check "two settings change" until_true heard 8

# Names
backend
check "a second one can't start" not env DBUS_SESSION_BUS_ADDRESS="$bus_address" timeout 5 "${program[@]}" --backend
check "the first one goes on" kill -0 $portal
stop_program $portal
check "without it, the name is free" until_true not owned application $service
start --backend
check "only a backend" not owned application org.freedesktop.portal.Desktop
check "has the settings" value Read "$appearance reduced-motion" "<uint32 1>"
if ((UID)); then
    sed "s#unix:path=/run/ocean/bus#unix:path=$work/policy-bus#" "$root/config/dbus/openwave-session-bus.conf" > session.conf
    first=$bus_daemon
    start_bus --config-file="$work/session.conf"
    connect policy > /dev/null
    for name in org.freedesktop.portal.Desktop org.freedesktop.impl.portal.desktop.openwave org.openwave.Prompt; do
        check "others can't take $name" not ask call policy org.freedesktop.DBus /org/freedesktop/DBus org.freedesktop.DBus RequestName '(su)' "('$name', 4)"
        check "on OpenWave's bus" same "${reply%%: *}" org.freedesktop.DBus.Error.AccessDenied
    done
    stop_program $bus_daemon
    bus_daemon=$first
fi
finish
