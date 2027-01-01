#!/bin/bash
# test-wallpaperagentd.sh: wallpapers and appearances, with the service on a private bus and its files in an empty folder
source "$(dirname "$0")/../../../../scripts/tests/checks.sh"
source "$root/scripts/tests/target.sh"
source "$root/scripts/tests/bus.sh"
tests=$root/userspace/daemons/wallpaperagentd/tests libraries_used="gio-2.0 libxml-2.0 libselinux libpng libjpeg zlib"
compile authorization "$libraries_used" "$tests/authorization.c" -lm & authorization=$!
compile picture "libpng libjpeg" "$tests/pictures.c" & pictures=$!
compile wallpaperagentd "$libraries_used" "$tests/../main.c" "$identity" "$xml" -lm
wait $pictures
wait $authorization
check "who may change what" ./authorization
mkdir root pictures

service=org.openwave.Wallpaper path=/org/openwave/Wallpaper interface=org.openwave.Wallpaper1
daemon=
trap 'stop_program $daemon; stop_bus; rm -rf "$work"' EXIT
start_bus
start_client
connect settings > /dev/null
connect ocean > /dev/null
ask listen ocean "$service" "$path" "$interface" Changed > /dev/null
DBUS_SYSTEM_BUS_ADDRESS=$bus_address DBUS_SESSION_BUS_ADDRESS=$bus_address ./wallpaperagentd --root "$work/root" > daemon.log 2>&1 &
daemon=$!
until_true owned settings $service > /dev/null || { cat daemon.log; exit 1; }

# Where the files of this user are
user=$(id -u) system=root/System/QuickMenu/Appearances
wallpapers=/var/openwave/wallpaper$( ((!user)) || echo "/users/$user")
store=root/var/openwave/appearances/users/$user
mkdir -p $system
draw() { ./picture draw "pictures/$1" "${@:2}"; } # FILE KIND WIDTH HEIGHT COLORS [down]
digest() { sha256sum < "$1" | cut -d ' ' -f 1; }
appearance() { printf '[Desktop Entry]\nType=X-OpenWave-Appearance\nName=X\n%s' "${2:+X-OpenWave-Appearance-Wallpaper=$2$'\n'}" > "$system/$1.desktop"; } # ID [PICTURE]
install_picture() { cp "pictures/$1" $system/; appearance "${1%.*}" "$1"; }
current() { answers "('$wallpapers/$1.png', '$1')" settings GetCurrent; } # DIGEST
apply() { call settings ApplyAppearance '(s)' "('$1',)"; }
applies() { answers "('$2',)" settings ApplyAppearance '(s)' "('$1',)"; } # ID DIGEST
refused() { denied "org.openwave.Wallpaper.$1" settings ApplyAppearance '(s)' "(\"$2\",)"; }
# looks ID X Y RED GREEN BLUE [TOLERANCE]: this appearance fills the screen, and has about this color there
looks()
{
    local size color i wanted=("${@:4:3}")
    apply "$1" && call settings GetCurrent && [[ $reply =~ \'([0-9a-f]{64})\' ]] || return 1
    read -r size color <<< "$(./picture look "root$wallpapers/${BASH_REMATCH[1]}.png" "$2" "$3")"
    echo "$size $color"
    [[ $size == 768x1366 ]] || return 1
    read -ra color <<< "$color"
    for i in 0 1 2; do
        ((color[i] - wanted[i] <= ${7:-6} && wanted[i] - color[i] <= ${7:-6})) || return 1
    done
}

# The wallpaper
check "no wallpaper first" answers "('', '')" settings GetCurrent
draw blue.png png 768 1366 195078
blue=$(digest pictures/blue.png)
check "setting one" answers "('$blue',)" settings SetWallpaper '()' '()' pictures/blue.png
check "is the current one" current "$blue"
check "stays as it was" cmp pictures/blue.png "root$wallpapers/$blue.png"
check "others hear of it" says "ok 1 ('$wallpapers/$blue.png', '$blue')" ask heard ocean
echo tampered >> "root$wallpapers/$blue.png"
check "one that was changed isn't used" answers "('', '')" settings GetCurrent

# The size of everything on the screen
check "a normal size first" answers "('default',)" settings GetDisplaySize
for size in large small default large; do
    check "setting it" call settings SetDisplaySize '(s)' "('$size',)"
    check "to $size" answers "('$size',)" settings GetDisplaySize
done
for size in huge "" Large ../large; do
    check "not to '$size'" denied InvalidDisplaySize settings SetDisplaySize '(s)' "('$size',)"
done
check "which stays" answers "('large',)" settings GetDisplaySize

# Applying appearances
draw dusk.png png 768 1366 c8783c
install_picture dusk.png
appearance nowall
printf 'not a png at all\n%.0s' {1..8} > $system/corrupt.png
appearance corrupt corrupt.png
dusk=$(digest pictures/dusk.png)
check "an appearance" applies dusk "$dusk"
check "sets its wallpaper" current "$dusk"
check "as it is" cmp pictures/dusk.png "root$wallpapers/$dusk.png"
for id in missing ../dusk Dusk "" du/sk; do
    check "not '$id'" refused "InvalidAppearance: " "$id"
done
check "one that isn't there says so" refused "InvalidAppearance: GDBus.Error:org.openwave.Wallpaper.InvalidAppearance: The appearance is not installed" missing
check "a broken picture, too" refused "InvalidImage: GDBus.Error:org.openwave.Wallpaper.InvalidImage: The image must be a PNG or JPEG" corrupt
check "nothing changes then" current "$dusk"
check "and dusk stays" same "$(< $store/current)" dusk
check "one without a picture" applies nowall ""
check "is remembered" same "$(< $store/current)" nowall
check "but the wallpaper stays" current "$dusk"
check "and back" applies dusk "$dusk"
check "is remembered, too" same "$(< $store/current)" dusk

# Saving them
draw sunset.png png 768 1366 f0a05a
draw night.png png 768 1366 0a141e
touch pictures/nothing
save() { call settings SaveAppearance '(ssd)' "('$1', '$2', $3)" "pictures/$4"; } # ID NAME HUE PICTURE
saves() { answers "('$1',)" settings SaveAppearance '(ssd)' "('$2', '$3', $4)" "pictures/$5"; } # NEW-ID ID NAME HUE PICTURE
bad() { denied "$1" settings SaveAppearance '(ssd)' "('$2', $3, $4)" "pictures/$5"; }
check "a new one" saves my-sunset "" "My Sunset" 0.1 sunset.png
for line in Type=X-OpenWave-Appearance "Name=My Sunset" X-OpenWave-Appearance-Hue=0.1000 X-OpenWave-Appearance-Order=1010 \
    X-OpenWave-Appearance-Wallpaper=my-sunset-wallpaper.png; do
    check "has $line" grep -qx -- "$line" $store/my-sunset.desktop
done
check "and its picture" cmp pictures/sunset.png $store/my-sunset-wallpaper.png
check "everyone may read it" same "$(stat -c %a $store/my-sunset.desktop)" 644
check "it can be applied" applies my-sunset "$(digest pictures/sunset.png)"
check "the same name again" saves my-sunset-2 "" "My Sunset" 0.2 sunset.png
check "the name of a system one" saves dusk-2 "" Dusk 0.3 sunset.png
check "a name without letters" saves a "" "  !!  " 0.3 sunset.png
check "one with an umlaut" save "" "Über Wave" 0.3 sunset.png
check "loses it" same "${reply:0:10}" "('ber-wave"
check "one with a backslash" saves back-slash "" 'Back\\slash' 0.3 sunset.png
check "keeps it" grep -qxF 'Name=Back\\slash' $store/back-slash.desktop
check "a new name and no picture" saves my-sunset my-sunset Renamed 0.5 nothing
for line in Name=Renamed X-OpenWave-Appearance-Hue=0.5000 X-OpenWave-Appearance-Order=1010; do
    check "changes to $line" grep -qx -- "$line" $store/my-sunset.desktop
done
check "the picture stays" cmp pictures/sunset.png $store/my-sunset-wallpaper.png
check "another picture" saves my-sunset my-sunset Renamed 0.5 night.png
check "replaces it" cmp pictures/night.png $store/my-sunset-wallpaper.png
check "no half files are left" same "$(find $store -name '*.tmp.*')" ""
check "no name" bad "The name must be" "" "''" 0.1 sunset.png
check "a long name" bad "The name must be" "" "'$(printf 'x%.0s' {1..33})'" 0.1 sunset.png
check "two lines" bad "The name must be" "" "'bad\\nname'" 0.1 sunset.png
check "a high hue" bad "The hue must be" "" "'Hue'" 2.0 sunset.png
check "a low hue" bad "The hue must be" "" "'Hue'" -0.1 sunset.png
cp $system/corrupt.png pictures/
check "a broken picture" bad "InvalidImage" "" "'Corrupt'" 0.1 corrupt.png
check "no picture" bad "A wallpaper image is required" "" "'NoImage'" 0.1 nothing
check "changing one that isn't there" bad "does not exist" missing "'Name'" 0.1 nothing
check "with a path" bad "is invalid" ../dusk "'Name'" 0.1 nothing
check "or of the system" bad "does not exist" dusk "'Name'" 0.1 nothing
check "doesn't make one" absent $store/dusk.desktop
count=$(find $store -name '*.desktop' | wc -l)
for ((; count < 32; count++)); do
    save "" "Filler $count" 0.4 sunset.png > /dev/null
done
check "32 are enough" bad "Too many" "" "'One too many'" 0.4 sunset.png

# Deleting them
delete() { call settings DeleteAppearance '(s)' "('$1',)"; }
check "deleting one" delete my-sunset-2
check "removes the file" absent $store/my-sunset-2.desktop
check "and the picture" absent $store/my-sunset-2-wallpaper.png
check "it is gone" refused InvalidAppearance my-sunset-2
cp $system/dusk.desktop $store/../other.desktop
for id in missing ../other dusk; do
    check "not $id" denied InvalidAppearance settings DeleteAppearance '(s)' "('$id',)"
done
check "the one of somebody else stays" test -f $store/../other.desktop
check "the system's stays" test -f $system/dusk.desktop

# Pictures of every size and kind
draw tall.png png 768 1700 285aa0
draw wide.png png 2428 1366 285aa0
for name in tall wide; do
    install_picture $name.png
    check "$name pictures stay as they are" applies $name "$(digest pictures/$name.png)"
done
draw short.png png 768 1000 285aa0
draw overlong.png png 768 4097 285aa0
draw neither.png png 800 1400 285aa0
draw landscape.png png 3000 1000 ff0000,00ff00,0000ff
draw portrait.jpg jpeg 1000 4000 ff0000,00ff00,0000ff down
draw tiny.png png 40 40 5a8cc8
draw translucent.png alpha 500 900 ffffff
draw gray.png gray 900 700 505050
draw palette.png palette 900 700 14c832
draw sixteen.png sixteen 900 700 404040
draw linear.png linear 900 700 404040
draw progressive.jpg progressive 1200 800 0ac81e
draw grayjpeg.jpg gray-jpeg 900 900 646464
draw cmyk.jpg cmyk-jpeg 300 300 000000
draw giant.png gray 9000 8000 070707
printf 'GIF89a%0100d' 0 > pictures/other.gif
for file in short.png overlong.png neither.png landscape.png portrait.jpg tiny.png translucent.png gray.png palette.png sixteen.png linear.png \
    progressive.jpg grayjpeg.jpg cmyk.jpg giant.png other.gif; do
    install_picture $file
done
for name in short overlong neither; do
    check "a picture that is $name" looks $name 400 700 40 90 160
done
check "the middle of a wide one" looks landscape 10 10 0 255 0
check "on both sides" looks landscape 760 1350 0 255 0
check "the middle of a tall one" looks portrait 384 683 0 255 0 40
check "a tiny one" looks tiny 400 700 90 140 200
check "half transparent is on black" looks translucent 100 100 128 128 128 3
check "gray" looks gray 400 700 80 80 80
check "a palette" looks palette 400 700 20 200 50
check "16 bits" looks sixteen 400 700 64 64 64
check "16 bits of light" looks linear 400 700 137 137 137
check "a progressive JPEG" looks progressive 400 600 10 200 30 12
check "a gray one" looks grayjpeg 300 300 100 100 100 8
check "not CMYK" refused InvalidImage cmyk
check "not one with 72 megapixels" refused InvalidImage giant
check "not a GIF" refused InvalidImage other
check "they aren't remembered" same "$(< $store/current)" grayjpeg
rm $store/filler-*
draw photo.jpg jpeg 2000 1500 ff0000,00ff00,0000ff
check "saving a photo" saves from-photo "" "From Photo" 0.3 photo.jpg
check "fills the screen" looks from-photo 384 683 0 255 0 40
check "a tiny wallpaper" call settings SetWallpaper '()' '()' pictures/tiny.png
check "is made larger, too" same "${#reply}" 69
finish
