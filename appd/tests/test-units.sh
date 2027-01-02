#!/bin/bash
# test-units.sh: parts of appd by themselves: the environment and the output of applications, what they do in the background, accounts, and manifests
source "$(dirname "$0")/../../../../scripts/tests/checks.sh"
source "$root/scripts/tests/target.sh"
appd=$root/userspace/daemons/appd tests=$root/userspace/daemons/appd/tests
glib="gio-2.0 gio-unix-2.0" selinux="-I$root/userspace/security/selinux"
compile environment "$glib" "$selinux" "$tests/environment.c" & environment=$!
compile output "$glib" "$selinux" "$tests/output.c" & output=$!
compile accounts "$glib" "$selinux" "$tests/accounts.c" & accounts=$!
compile background "$glib" "$tests/background.c" "$appd/background.c" & background=$!
compile manifests "$glib Qt6Core libselinux" "-I$appd" "$tests/registry-contract/manifests.cpp" "$appd"/{manifest.cpp,registry.c,identity.c,desktop.c,desktop-registry.c,user-entries.c,android-support.c} & manifests=$!

# The environment, and what an application writes
wait $environment
check "the environment of applications" ./environment
wait $output
mkdir output-of-applications
check "their output" env TMPDIR="$work/output-of-applications" bash -c './output 2> written'
check "is reported in one line" same "$(wc -l < written)" 1
check "that names the application" same "$(cut -c 1-54 written)" 'appd: child appId=org.openwave.test pid=123 stderr="xx'
check "doesn't pretend to be more lines" holds written '\nforged-line\t\"quoted\"\n'
check "and isn't long" test "$(wc -c < written)" -lt 8400

# What happens to applications that aren't on the screen. The clock runs, so this takes 25 seconds.
wait $background
check "sleep and refresh in the background" env TMPDIR="$work" bash -c './background 2> /dev/null'

# Accounts. fakeroot lets the test create files of other users.
wait $accounts
check "accounts" env OPENWAVE_ACCOUNT_TEST_ROOT="$work" fakeroot -- ./accounts

# in_sandbox ROOT PROGRAM [WORD...]: in a system of its own, with the SDK in /sdk and what is in $mounts
mounts=()
in_sandbox()
{
    bwrap --unshare-user --uid 0 --gid 0 --unshare-pid --die-with-parent --bind "$1" / --ro-bind "$sysroot" /sdk --proc /proc --dev /dev \
        "${mounts[@]}" -- "/sdk${loader#"$sysroot"}" --library-path "${libraries//"$sysroot"//sdk}" "${@:2}"
}
# The account file is a link to a folder that applications see read-only
put passwd/system/etc/hostname
put passwd/accounts/passwd "root:x:0:0:root:/root:/bin/sh
owapp200000:x:200000:200000:OpenWave application:/app:/bin/false
"
ln -s ../var/lib/openwave-accounts/passwd passwd/system/etc/passwd
cp passwd/accounts/passwd passwd/before
mounts=(--ro-bind passwd/accounts /var/lib/openwave-accounts --ro-bind passwd/system/etc /etc --ro-bind accounts /probe)
check "applications find their account, and can't change it" in_sandbox passwd/system /probe --sandbox-probe
mounts=()
check "nothing was written" cmp passwd/before passwd/accounts/passwd

# Manifests: which applications appd finds. Each one has a desktop entry.
wait $manifests
bundle() # FOLDER ID [CHANGES]
{
    put "system/$1/$2/bin/app" fixture
    chmod 755 "system/$1/$2/bin/app"
    put "system/$1/$2/share/applications/$2.desktop" "[Desktop Entry]
Type=Application
Name=Fixture
Exec=/System/Services/openwave-launch $2
X-OpenWave-AppId=$2
"
    jq -n --arg id "$2" "{schemaVersion: 1, id: \$id, name: \"Fixture\", version: \"1\", runtime: \"openwave-qt\", executable: \"bin/app\",
        permissions: [], sandbox: {enabled: true, profile: \"standard\"}} + {${3:-}}" > "system/$1/$2/manifest.json"
}
umask 022
bundle System/Applications org.example.system
bundle Applications org.example.user
bundle System/Applications org.example.quiet 'type: "system", windowless: true'
bundle Applications org.example.news 'backgroundRefresh: true'
bundle Applications org.example.badnews 'backgroundRefresh: "often"'
bundle Applications org.example.hidden 'type: "application", windowless: true'
bundle System/Applications org.example.duplicate
bundle Applications org.example.duplicate
bundle Applications org.example.invalidschema 'schemaVersion: 2'
bundle Applications org.example.unsafe 'sandbox: {enabled: false, profile: "standard"}'
bundle Applications org.example.traversal 'executable: "../outside"'
bundle Applications org.example.component 'role: "background"'
bundle Applications com.openwave.impostor
bundle System/Applications com.openwave.shell 'role: "compositor"'
bundle System/Applications org.example.noentry
rm system/System/Applications/org.example.noentry/share/applications/*
cp manifests system/
check "the manifests" in_sandbox system /manifests
finish
