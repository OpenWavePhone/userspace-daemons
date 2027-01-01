#!/bin/bash
# test-cellular.sh [SCENARIO...]: the modem and mobile data of connectivityd. Every scenario has a system bus, users and a network of
# its own, which needs user namespaces. The ones about other users need newuidmap as well, unless root starts the test, and the ones with
# a network card need NetworkManager; CONNECTIVITY_NETWORK_MANAGER names another one.
programs=${CELLULAR_PROGRAMS:-}
source "$(dirname "$0")/../../../../scripts/tests/checks.sh"
umask 022
if [[ -n $programs ]]; then cp "$programs"/{bus,modem,connectivityd} .; else source "$root/scripts/tests/target.sh"; fi
source "$root/scripts/tests/bus.sh"
service=org.openwave.Connectivity path=/org/openwave/Connectivity interface=org.openwave.Connectivity1
manager=${CONNECTIVITY_NETWORK_MANAGER:-NetworkManager}
link="link=interface mobile0 address 10.20.30.2 prefix 24 gateway 10.20.30.1 servers 10.20.30.53,10.20.30.54"

# ---- What the scenarios use

# modem KIND [KEY=VALUE...]: see modem.c. There can be one of each kind.
declare -A modems to from
modem()
{
    local fd line
    rm -f "$1".{in,out}
    mkfifo "$1".{in,out}
    ./modem "$@" < "$1.in" > "$1.out" &
    modems[$1]=$!
    exec {fd}> "$1.in"; to[$1]=$fd
    exec {fd}< "$1.out"; from[$1]=$fd
    read -r -t 10 -u ${from[$1]} line && [[ $line == ready ]] || { echo "the modem doesn't start"; exit 1; }
}
tell() # KIND WORD...: its answer is $said_back
{
    local IFS=$'\t'
    printf '%s\n' "${*:2}" >&${to[$1]}
    IFS= read -r -t 10 -u ${from[$1]} said_back
}
change() { tell "$@" && [[ $said_back == ok ]] || { echo "the modem doesn't change"; exit 1; }; } # KIND KEY=VALUE...
gone() { stop_program ${modems[$1]}; }
asked() { tell "$1" calls && same "$said_back" "${2:-}"; } # KIND WORDS
still_asked() { until_true asked "$@" && sleep 0.5 && asked "$@"; }
connects() { tell half calls && grep -o connect <<< "$said_back" | wc -l; }

state() { call root GetState; }
has() { local part; state > /dev/null; for part in "$@"; do [[ $reply == *"$part"* ]] || { echo "without $part: $reply"; return 1; }; done; }
number_is() { answers "('$1',)" root GetCellularNumber; }
# shows MODEM SIM STRENGTH CARRIER NUMBER
shows()
{
    until_true has "'cellularModemAvailable': <$1>" "'cellularSimPresent': <$2>" "'cellularStrength': <uint32 $3>" "'cellularOperator': <'$4'>" &&
        until_true number_is "$5"
}
binder() { shows true true 80 "Binder Network" +15550000000; }
managed() { shows true true 67 "OpenWave Test" +10000000000; }
nothing() { shows false false 0 "" ""; }
data() { until_true has "'mobileDataState': <'$1'>" "'mobileDataRoaming': <${2:-false}>"; } # STATE [ROAMING]
radio() { call root SetCellularEnabled '(b)' "($1,)"; }
# as USER METHOD [VALUE...]: a program of this user
as()
{
    setpriv --reuid "$1" --regid "$1" --clear-groups gdbus call --system --timeout 5 --dest $service --object-path $path --method $interface."$2" "${@:3}" 2>&1
}
forbidden() { ! as "${@:2}" > answer && grep -F "GDBus.Error:$1: " answer; } # ERROR USER METHOD [VALUE...]
ocean=1000 application=1001

start_service()
{
    ./connectivityd >> service.log 2>&1 &
    connectivityd=$!
    until_true state > /dev/null || { cat service.log; exit 1; }
}
start()
{
    mount -t tmpfs tmpfs /run
    mkdir -p /run/dbus /run/openwave settings
    printf 'root:x:0:0::/:/bin/sh\nocean:x:%s::/:/bin/sh\napplication:x:%s::/:/bin/sh\n' $ocean:$ocean $application:$application > passwd
    printf 'root:x:0:\nocean:x:%s:\napplication:x:%s:\n' $ocean $application > group
    mount --bind passwd /etc/passwd
    mount --bind group /etc/group
    cat > bus.conf <<END
<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-BUS Bus Configuration 1.0//EN" "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <type>system</type>
  <auth>EXTERNAL</auth>
  <listen>unix:path=/run/dbus/system_bus_socket</listen>
  <policy context="default">
    <allow user="*"/>
    <deny own="*"/>
    <deny send_type="method_call"/>
    <allow send_type="signal"/>
    <allow send_requested_reply="true" send_type="method_return"/>
    <allow send_requested_reply="true" send_type="error"/>
    <allow receive_type="method_call"/>
    <allow receive_type="method_return"/>
    <allow receive_type="error"/>
    <allow receive_type="signal"/>
    <allow send_destination="org.freedesktop.DBus" send_interface="org.freedesktop.DBus"/>
  </policy>
  <policy user="root">
    <allow own="org.freedesktop.ModemManager1"/>
    <allow send_destination="org.freedesktop.ModemManager1"/>
    <allow own="com.openwave.half"/>
    <allow send_destination="com.openwave.half"/>
    <allow own="org.freedesktop.NetworkManager"/>
    <allow send_destination="org.freedesktop.NetworkManager"/>
  </policy>
  <include>$root/config/dbus/org.openwave.Connectivity.conf</include>
</busconfig>
END
    export DBUS_SYSTEM_BUS_ADDRESS=unix:path=/run/dbus/system_bus_socket XDG_CONFIG_HOME=$work/settings
    start_bus --config-file="$work/bus.conf"
    start_client
    connect root > /dev/null
    start_service
}

# network KIND...: a card with the name mobile0, and NetworkManager
network()
{
    ip link add mobile0 "$@"
    mount -t tmpfs tmpfs /etc/NetworkManager
    mount -t tmpfs tmpfs /var/lib/NetworkManager
    mkdir /run/NetworkManager
    printf '[main]\nplugins=keyfile\ndns=none\nno-auto-default=*\n' > /etc/NetworkManager/NetworkManager.conf
    mount -t sysfs -o ro sysfs /sys # Read-only, as in a container: otherwise NetworkManager asks this computer's udev about the card.
    $manager --no-daemon --log-level=INFO --config=/etc/NetworkManager/NetworkManager.conf --system-config-dir=/etc/NetworkManager/none > manager.log 2>&1 &
    network_manager=$!
    until_true has "'networkManagerAvailable': <true>"
}
ethernet=(type veth peer name network0)
card_has() { says "$1" ip address show mobile0; }
route() { says "$1" ip "${2:--4}" route; } # PART [-6]
no_route() { same "$(ip route)" ""; }

# ---- The scenarios

scenario_without_a_modem()
{
    check "nothing is there" nothing
}
scenario_half()
{
    modem half
    check "HALF's modem" binder
    change half signal=25
    check "another signal" shows true true 25 "Binder Network" +15550000000
    change half carrier= "numbers=|  +16660000000 "
    check "the SIM's name when there is no other" shows true true 25 "Binder SIM" +16660000000
    change half status=searching "carrier=Binder Network"
    check "searching" shows true true 0 "Binder SIM" +16660000000
    change half status=roaming
    check "roaming" shows true true 25 "Binder Network" +16660000000
    change half sim=false
    check "without a SIM" shows true false 25 "" ""
    change half present=false
    check "without a modem" nothing
    change half present=true sim=true
    check "with both again" shows true true 25 "Binder Network" +16660000000
    gone half
    check "without HALF" nothing
}
scenario_half_radio()
{
    modem half online=false
    check "the radio comes on" binder
    check "once" still_asked half "radio on"
}
scenario_half_flight_mode()
{
    modem half
    check "the modem" binder
    check "its radio" still_asked half "radio on"
    check "flight mode" radio false
    check "turns it off" still_asked half "radio on, radio off"
    check "without a network" shows true true 0 "Binder SIM" +15550000000
    check "flight mode ends" radio true
    check "and it comes back" still_asked half "radio on, radio off, radio on"
    check "with the network" binder
}
scenario_half_later_in_flight_mode()
{
    check "flight mode" radio false
    modem half
    check "is for a modem that comes later" still_asked half "radio off"
    change half present=false
    change half present=true online=true
    check "and when it comes again" still_asked half "radio off, radio off"
}
scenario_half_refuses()
{
    modem half online=false refuse=true
    check "the radio" still_asked half "radio on"
    change half signal=10
    check "isn't asked for all the time" still_asked half "radio on"
}
scenario_half_restarts()
{
    check "flight mode" radio false
    modem half
    check "the radio is off" still_asked half "radio off"
    gone half
    check "without HALF" nothing
    modem half
    check "a new HALF hears of it" still_asked half "radio off"
}
scenario_both()
{
    modem half
    check "HALF's modem" binder
    modem manager
    check "ModemManager's comes first" managed
    gone manager
    check "then HALF's again" binder
}
scenario_access_point()
{
    check "no modem" data Unavailable
    check "no mobile data" denied org.openwave.Connectivity.Unavailable root SetMobileDataEnabled '(b)' '(true,)'
    modem half
    check "no access point" data NoAccessPoint
    check "only the radio" still_asked half "radio on"
    check "an access point" call root SetAccessPoint '(sss)' "('internet', 'someone', 'secret')"
    check "connects" data Connected
    check "with what it needs" still_asked half "radio on, access point internet someone secret dual, connect"
    check "its name and user" answers "('internet', 'someone')" root GetAccessPoint
    check "aren't for everyone" not has someone
    check "mobile data off" call root SetMobileDataEnabled '(b)' '(false,)'
    check "is off" data Off
    check "roaming" call root SetMobileDataRoaming '(b)' '(true,)'
    check "stays off" data Off true
    check "mobile data on" call root SetMobileDataEnabled '(b)' '(true,)'
    check "connects again" data Connected true
    change half present=false
    check "without a modem there is none" data Unavailable
}
scenario_dropped_data()
{
    local signal
    modem half data=on "$link"
    check "mobile data" data Connected
    change half data=ready
    check "comes back" data Connected
    check "after asking once" still_asked half "radio on, connect"
    change half data=ready data_refuse=true
    check "when the network refuses" data Connecting
    check "it is tried again" until_true eval '(($(connects) >= 2))'
    for signal in 0 1 2 3 4; do change half signal=$signal; done
    check "but not all the time" eval '(($(connects) <= 3))'
    change half data=waiting
    check "the modem can wait by itself" data Waiting
}
scenario_users_data()
{
    local user error
    modem half
    check "the modem" still_asked half "radio on"
    while read -r user error; do
        check "$user can't turn it on" forbidden $error $user SetMobileDataEnabled true
        check "$user can't use it abroad" forbidden $error $user SetMobileDataRoaming true
        check "$user can't change the access point" forbidden $error $user SetAccessPoint internet "''" "''"
        check "$user can't see it" forbidden $error $user GetAccessPoint
    done <<END
$application org.freedesktop.DBus.Error.AccessDenied
$ocean org.openwave.Connectivity.Unauthorized
END
    check "nothing was asked" still_asked half "radio on"
}
a_card() # KIND...
{
    check "NetworkManager" network "$@"
    modem half data=on "$link"
    check "the route" until_true route "default via 10.20.30.1 dev mobile0 proto static metric 700"
    check "the address" until_true card_has 10.20.30.2/24
    check "mobile data is the connection" until_true has "'primaryConnection': <'cellular'>"
    check "its name servers" has "'dnsServers': <['10.20.30.53', '10.20.30.54']>"
    check "it is no ethernet" has "'ethernetDeviceAvailable': <false>"
    change half "link=interface mobile0 address6 2001:db8::2 prefix6 64 gateway6 fe80::1 servers6 2001:db8::53"
    check "the IPv6 route" until_true route "default via fe80::1 dev mobile0 proto static metric 700" -6
    check "the IPv6 address" until_true card_has 2001:db8::2/64
    check "the old address goes" until_true not card_has 10.20.30
    change half "link=interface mobile0 address 10.20.30.2 prefix 0 gateway - servers 10.20.30.53,10.20.30.54"
    check "a route without a gateway" until_true route "default dev mobile0 proto static scope link metric 700"
    check "the address alone" until_true card_has 10.20.30.2/32
    change half data=waiting
    check "without data there is no route" until_true no_route
    check "and no address" until_true not card_has 10.20.30
}
scenario_card_like_ethernet() { a_card "${ethernet[@]}"; }
scenario_card_of_a_modem() { a_card type ifb; }
scenario_card_after_a_restart()
{
    check "NetworkManager" network "${ethernet[@]}"
    modem half data=on "$link"
    check "the route" until_true route "metric 700"
    check "nothing is saved" absent /etc/NetworkManager/system-connections
    stop_program $connectivityd
    change half "${link/10.20.30.2/10.20.30.9}"
    start_service
    check "a new service has the new address" until_true card_has 10.20.30.9/24
    check "and not the old one" not card_has 10.20.30.2/24
    check "NetworkManager goes on" kill -0 $network_manager
}
scenario_card_that_comes_later()
{
    check "NetworkManager" network "${ethernet[@]}"
    ip link delete mobile0
    modem half data=on "$link"
    check "mobile data" data Connected
    ip link add mobile0 "${ethernet[@]}"
    check "waits for the card" until_true route "metric 700"
}
scenario_manager()
{
    modem manager
    check "ModemManager's modem" managed
    change manager signal=12
    check "another signal" shows true true 12 "OpenWave Test" +10000000000
    change manager carrier= "numbers=|  +19999999999 "
    check "the SIM's name when there is no other" shows true true 12 "SIM Carrier" +19999999999
    change manager sim=false signal=400
    check "without a SIM, and too much signal" shows true false 100 "" ""
    change manager present=false
    check "without a modem" nothing
    change manager present=true sim=true signal=40 carrier=Back numbers=
    check "with both again" shows true true 40 Back ""
    gone manager
    check "without ModemManager" nothing
    modem manager signal=5
    check "with a new one" shows true true 5 "OpenWave Test" +10000000000
}
scenario_manager_enables()
{
    modem manager state=3
    check "the modem is enabled" still_asked manager enable
    change manager state=3
    check "once" still_asked manager enable
}
scenario_manager_locked()
{
    modem manager state=2
    check "a locked modem is left alone" still_asked manager ""
    change manager state=3
    check "until it is unlocked" still_asked manager enable
}
scenario_manager_flight_mode()
{
    modem manager
    check "the modem" managed
    check "is on already" still_asked manager ""
    check "flight mode" radio false
    check "saves power" still_asked manager "power 2"
    change manager signal=0
    check "once" still_asked manager "power 2"
    check "flight mode ends" radio true
    check "and it is enabled" still_asked manager "power 2, enable"
    check "flight mode again" radio false
    check "works again" still_asked manager "power 2, enable, power 2"
}
scenario_manager_disabled()
{
    modem manager
    check "the modem" managed
    change manager state=3
    check "is enabled again" still_asked manager enable
    check "flight mode" radio false
    check "turns it off" still_asked manager "enable, power 2"
}
scenario_manager_locked_in_flight_mode()
{
    modem manager state=2
    check "a locked modem is left alone" still_asked manager ""
    check "but not" radio false
    check "in flight mode" still_asked manager "power 2"
}
scenario_manager_without_low_power()
{
    modem manager low_power=false
    check "the modem" managed
    check "flight mode" radio false
    check "disables it, and tries twice" still_asked manager "power 2, disable, power 2, disable"
    change manager signal=3
    check "but not more" still_asked manager "power 2, disable, power 2, disable"
    check "flight mode ends" radio true
    check "and it is enabled" still_asked manager "power 2, disable, power 2, disable, enable"
}
scenario_manager_later_in_flight_mode()
{
    check "flight mode" radio false
    modem manager
    check "is for a modem that comes later" still_asked manager "power 2"
    gone manager
    check "without one" nothing
    modem manager state=3 power=2
    check "one that is off stays as it is" still_asked manager ""
}
scenario_manager_refuses()
{
    modem manager state=3 refuse=true
    check "the modem" still_asked manager enable
    change manager signal=10
    change manager signal=20
    check "isn't asked all the time" still_asked manager enable
    check "but when the user wants it" radio true
    check "again" still_asked manager "enable, enable"
}
scenario_users_radio()
{
    modem manager
    check "the modem" managed
    check "applications can't" forbidden org.freedesktop.DBus.Error.AccessDenied $application SetCellularEnabled false
    check "other programs of Ocean's user neither" forbidden org.openwave.Connectivity.Unauthorized $ocean SetCellularEnabled false
    check "nothing was asked" still_asked manager ""
}
scenario_signals()
{
    heard_of() { ask heard root && (($(cut -d ' ' -f 1 <<< "$reply") $1)); } # like "== 3"
    modem manager
    check "the modem" managed
    connect listener > /dev/null
    ask listen root $service $path $interface StateChanged > /dev/null
    change manager signal=67
    sleep 1
    check "the same signal is no news" heard_of "== 0"
    change manager signal=30
    check "another one is" until_true heard_of "> 0"
}
scenario_users_number()
{
    modem manager
    check "the modem" managed
    check "its number isn't for everyone" not has 10000000000
    check "applications see the state" as $application GetState
    check "without the number" not says 10000000000 as $application GetState
    check "and can't ask for it" forbidden org.freedesktop.DBus.Error.AccessDenied $application GetCellularNumber
    check "other programs of Ocean's user neither" forbidden org.openwave.Connectivity.Unauthorized $ocean GetCellularNumber
    # Ocean is the process that its service started. Here it waits for its record, and asks then.
    mkfifo go
    setpriv --reuid $ocean --regid $ocean --clear-groups sh -c 'read go; exec "$@"' sh gdbus call --system --timeout 5 \
        --dest $service --object-path $path --method $interface.GetCellularNumber < go > ocean 2>&1 &
    shell=$!
    exec {go}> go
    until_true grep -q '^Uid:[[:space:]]*'$ocean /proc/$shell/status
    echo "$shell $ocean $(sed 's/.*) //' /proc/$shell/stat | cut -d ' ' -f 20)" > /run/openwave/shell.pid.identity
    echo >&$go
    wait $shell || true
    check "Ocean itself can" same "$(< ocean)" "('+10000000000',)"
}

# ---- Each scenario in a system of its own, six at a time

if [[ -n $programs ]]; then
    start
    "scenario_$1"
    check "nothing bad was logged" lacks service.log CRITICAL
    finish
    exit
fi
daemons=$root/userspace/daemons/connectivityd half=$root/userspace/sdk/libopenwave-half
compile modem "gio-2.0 gio-unix-2.0" "$daemons/tests/modem.c" &
compile connectivityd "gio-2.0 gio-unix-2.0 libnm libxml-2.0 libselinux" "-I$half/include" -Wno-deprecated-declarations "$daemons"/*.c "$half"/*.c "$identity" "$xml"
wait $!
if (($# == 0)); then
    mapfile -t scenarios < <(declare -F | sed -n 's/^declare -f scenario_//p')
    set -- "${scenarios[@]}"
fi
mkdir results
users=(--map-auto --map-root-user)
if ((EUID == 0)); then users=()
elif ! command -v newuidmap > /dev/null; then users=(--map-root-user); fi
for scenario in "$@"; do
    if [[ $scenario == card* ]] && ! command -v ${manager%% *} > /dev/null; then echo "skipped $scenario: no NetworkManager"; continue; fi
    if [[ $scenario == users* && ${users[*]} == --map-root-user ]]; then echo "skipped $scenario: no newuidmap"; continue; fi
    while (($(jobs -pr | wc -l) >= 6)); do wait -n || true; done
    CELLULAR_PROGRAMS=$work unshare "${users[@]}" --mount --net --pid --uts --fork --mount-proc --kill-child \
        "$daemons/tests/test-cellular.sh" "$scenario" > "results/$scenario" 2>&1 < /dev/null &
done
wait
for scenario in results/*; do
    grep -vE '^[0-9]+ passed, [0-9]+ failed$' "$scenario" | sed "s/^FAIL/FAIL ${scenario#*/}:/" || true
    read -r good _ bad _ <<< "$(tail -n 1 "$scenario")"
    [[ $bad =~ ^[0-9]+$ ]] || { echo "FAIL ${scenario#*/} stopped"; good=0 bad=1; }
    passed=$((passed + good)) failures=$((failures + bad))
done
finish
