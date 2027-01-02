#!/bin/bash
# test-contactsd.sh: the contacts service on a private bus, with a database in a folder of the tests
source "$(dirname "$0")/../../../../scripts/tests/checks.sh"
source "$root/scripts/tests/target.sh"
source "$root/scripts/tests/bus.sh"
here=$root/userspace/daemons/contactsd used="gio-2.0 gio-unix-2.0 libxml-2.0 libselinux" qt=(-isystem "$sysroot/usr/include/qtcontacts-sqlite-qt6-extensions")
for module in Core Contacts Versit; do qt+=(-isystem "$sysroot/usr/include/Qt$module" "-lQt6$module"); done
compile client "gio-2.0 gio-unix-2.0" "$here/tests/client.c" & jobs=($!)
for file in "$here"/{main,store,card,number}.cpp; do
    compile "$(basename "$file" .cpp).o" "$used" -c -std=c++20 -Wall -Wextra -Wno-unused-command-line-argument -fPIC -DQT_NO_KEYWORDS \
        -DCONTACTS_TESTING "$file" "${qt[@]}" & jobs+=($!)
done
compile Identity.o "$used" -c -Wno-unused-command-line-argument "$identity" & jobs+=($!)
compile Xml.o "$used" -c -Wno-unused-command-line-argument "$xml" & jobs+=($!)
for job in "${jobs[@]}"; do wait $job; done
compile contactsd "$used" {main,store,card,number,Identity,Xml}.o "${qt[@]}" -lc++ -lc++abi -lunwind

daemon=
trap 'stop_program $daemon; stop_bus; rm -rf "$work"' EXIT
export CONTACTS_FOLDER=$work/contacts CONTACTS_SHELL=$work/shell QT_PLUGIN_PATH=$sysroot/usr/plugins LC_ALL=C.UTF-8
# No session bus: the database must not look for one.
unset DBUS_SESSION_BUS_ADDRESS
start_bus
start_client
connect watcher > /dev/null
export DBUS_SYSTEM_BUS_ADDRESS=$bus_address
start_service()
{
    # Qt's plugins look for their libraries where they are in OpenWave's image.
    LD_LIBRARY_PATH=$libraries ./contactsd >> daemon.log 2>&1 &
    daemon=$!
    until_true owned watcher org.openwave.Contacts || { cat daemon.log; exit 1; }
}
start_service
photos() { ls -A "$CONTACTS_FOLDER/photos" | wc -l; }
# What is still in the files of these words. The database keeps its text as UTF-16.
traces() { find "$CONTACTS_FOLDER" -type f -exec cat {} + | tr -d '\0' | grep -aoE "$1" | sort | uniq -c; }
for what in strangers shell editing photos numbers cards many; do
    check "$what" timeout 60 ./client $what
    check "no photo is left of \"$what\"" same "$(photos)" 0
done
! grep -h '^1000 contacts' said || true
check "nothing is left of deleted contacts" same "$(traces 'First499|Lovelace|Istanbul|rk@example|Jackson')" ""
check "a contact stays" timeout 20 ./client leave
check "its photo is there" same "$(photos)" 1
check "it is in the database" not same "$(traces 'Still|555 0102')" ""
check "a contact changes" timeout 20 ./client change
check "nothing is left of its old number" same "$(traces '555 0199')" ""
(umask 077; touch "$CONTACTS_FOLDER/photos/0c1f6a3e-0000-4000-8000-000000000000")
stop_program $daemon
check "the files are private" same "$(find "$CONTACTS_FOLDER" \( -type f -perm /077 -o -mindepth 1 -type d -perm /077 \) | wc -l)" 0
start_service
check "a photo that nobody has is gone" same "$(photos)" 1
check "the contact is there after a new start" timeout 20 ./client find
check "nothing is left of it in the database" same "$(traces 'Still|555 01')" ""
check "the service is still there" kill -0 $daemon
# The sysroot has no locales, and Qt says so at each start.
check "the log is silent" same "$(grep -v '^$' daemon.log | sed '/^Detected locale "C"/,/^for more information/d' | sort | uniq -c | head -n 20)" ""
finish
