#!/bin/bash
# test-camerad.sh: the camera service on a private bus, with a camera that the tests have made themselves. No camera of this
# computer is opened.
source "$(dirname "$0")/../../../../scripts/tests/checks.sh"
source "$root/scripts/tests/target.sh"
source "$root/scripts/tests/bus.sh"
tests=$root/userspace/daemons/camerad/tests libraries_used="gio-2.0 gio-unix-2.0 libxml-2.0 libselinux libjpeg"
compile pictures "$libraries_used" "$tests"/{picture.c,../picture.c,../choose.c} -lm & first=$!
compile client "$libraries_used" "$tests/client.c" -lm & second=$!
compile camerad "$libraries_used" -DCAMERA_TESTING "-DCAMERA_TRASH=\"$work/trash\"" \
    "$tests/device.c" "$tests"/../{main,choose,picture,album}.c "$identity" "$xml" -lm
wait $first
wait $second
check "the camera's pictures" ./pictures

daemon=
trap 'stop_program $daemon; stop_bus; rm -rf "$work"' EXIT
export CAMERA_HOME=$work/home
mkdir "$CAMERA_HOME"
# It takes paths with a zero after each one, as OpenWave's own helper does.
program trash 'tr "\000" "\n" | while read -r path; do rm "$path" && printf "OK\tx\t%s\n" "$path"; done'
start_bus
start_client
connect watcher > /dev/null
DBUS_SYSTEM_BUS_ADDRESS=$bus_address ./camerad > daemon.log 2>&1 &
daemon=$!
export DBUS_SYSTEM_BUS_ADDRESS=$bus_address
until_true owned watcher org.openwave.Camera || { cat daemon.log; exit 1; }
for what in strangers view light takeover unplugged; do
    check "$what" timeout 20 ./client $what
done
check "nobody has taken a picture yet" absent "$CAMERA_HOME/Pictures"
check "taking pictures" timeout 20 ./client pictures
check "nothing is left unfinished" same "$(ls -A "$CAMERA_HOME/Pictures/Camera" | grep -cv '^IMG_[0-9_]*\.jpg$')" 0
check "the folder is private" same "$(stat -c %a "$CAMERA_HOME/Pictures/Camera")" 700
echo secret > "$CAMERA_HOME/Pictures/Camera/secret.jpg"
ln -s "$work/daemon.log" "$CAMERA_HOME/Pictures/Camera/IMG_20200101_000000.jpg"
check "the Camera application's pictures" timeout 20 ./client album
rm -r "$CAMERA_HOME/Pictures"
mkdir elsewhere
ln -s "$work/elsewhere" "$CAMERA_HOME/Pictures"
check "no pictures through a link" not timeout 20 ./client pictures
check "nothing went there" same "$(ls -A elsewhere)" ""
check "the service is still there" kill -0 $daemon
check "it had nothing else to complain about" not grep -qE 'CRITICAL|assertion|runtime error' daemon.log
finish
