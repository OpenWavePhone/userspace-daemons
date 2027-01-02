#!/bin/bash
# test-openwave-portal.sh: the file portal on a private bus. Built with PORTAL_TESTING, it takes the files of users from a folder
# of this test, and this test as the program that lets them choose.
source "$(dirname "$0")/../../../../scripts/tests/checks.sh"
source "$root/scripts/tests/target.sh"
source "$root/scripts/tests/bus.sh"
compile portal "gio-2.0 gio-unix-2.0 libxml-2.0 libselinux" -DPORTAL_TESTING "$root/userspace/daemons/openwave-portal/main.c" "$identity" "$xml"
service=org.openwave.portal path=/org/openwave/portal/FileChooser interface=org.openwave.portal.FileChooser
portal=
trap 'stop_program $portal; stop_bus; rm -rf "$work"' EXIT
start_bus
start_client
connect backend > /dev/null
connect requester > /dev/null

files=$work/Data/Users/$(id -un) picture=89504e470d0a1a0a
mkdir -p "$files"
base64 -d > "$files/sample.png" <<< iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAAC0lEQVR4nGNgAAIAAAUAAaX2RUAAAAAASUVORK5CYII=
cp "$files/sample.png" outside.png
DBUS_SYSTEM_BUS_ADDRESS=$bus_address ./portal --test-root "$work" "$(readlink /proc/$bus_client/exe)" > portal.log 2>&1 &
portal=$!

# open_with METHOD [OPTIONS]: the new request is $request
open_with() { call requester "$1" '(a{sv})' "({${2:-}},)" && request=${reply#"('"} && request=${request%"',)"}; }
refused() { denied "$1" requester "$2" '(a{sv})' "({$3},)"; } # ERROR METHOD OPTIONS
list_of() { local text; printf -v text "'%s', " "$@"; echo "[${text%, }]"; }
complete() { call backend CompleteRequest '(ouas)' "('$request', 1, $(list_of "$@"))"; } # FILE...
too_bad() { denied "$1" backend CompleteRequest '(ouas)' "('$request', 1, $(list_of "${@:2}"))"; } # ERROR FILE...
# takes NAME...: the requester gets files with these names, and no others
takes()
{
    call requester TakeResult '(o)' "('$request',)" && [[ $reply == "(1, $(list_of "$@"), ["* ]] && (($(grep -o '[0-9]*' <<< "${reply##*[}" | wc -l) == $#))
}
nothing_taken() { call requester TakeResult '(o)' "('$request',)" && [[ $reply == *", [], [])" ]]; }
cancel() { call requester CancelRequest '(o)' "('$request',)" && nothing_taken; }
holds_file() { says "ok $1" ask read "${3:-0}" "$2"; } # HEX COUNT [NUMBER]
next_is() # METHOD PART...
{
    call backend NextRequest && [[ $reply == "('$request', '$1', "* ]] || return 1
    for part in "${@:2}"; do [[ $reply == *"$part"* ]] || { echo "without $part"; return 1; }; done
}
check "nobody lets users choose yet" until_true refused BackendUnavailable OpenFile ""
check "now this test does" call backend RegisterBackend

# Screenshots
save() { call "$1" SaveScreenshot '()' '()' "$2"; } # CONNECTION PICTURE
too_bad_picture() { denied "$1" backend SaveScreenshot '()' '()' "$2"; }
printf 'not a picture at all' > text
head -c 8 "$files/sample.png" > start
{ cat start; head -c 16777216 /dev/zero; } > big
check "screenshots aren't for applications" denied Unauthorized requester SaveScreenshot '()' '()' outside.png
for file in text start big; do
    check "not $file" too_bad_picture InvalidRequest $file
done
check "no folder was made" absent "$files/Pictures"
saved=()
for turn in 1 2 3; do
    check "a screenshot" save backend outside.png
    saved+=("$(sed "s/^('//; s/',)\$//" <<< "$reply")")
    file=${saved[-1]}
    check "has a name" same "$(sed 's/Screenshot .*\.png/NAME/' <<< "$file")" "$(realpath "$files")/Pictures/Screenshots/NAME"
    check "its content" cmp outside.png "$file"
    check "and is private" same "$(stat -c %a "$file")" 600
done
check "all have other names" same "$(printf '%s\n' "${saved[@]}" | sort -u | wc -l)" 3
rm -r "${files:?}/Pictures"
mkdir elsewhere
ln -s "$work/elsewhere" "$files/Pictures"
check "not through a link" too_bad_picture Unavailable outside.png
rm "$files/Pictures"
mkdir "$files/Pictures"
ln -s "$work/elsewhere" "$files/Pictures/Screenshots"
check "not even further inside" too_bad_picture Unavailable outside.png
check "nothing went there" same "$(ls -A elsewhere)" ""
rm -r "${files:?}/Pictures"

# Choosing a file
check "a folder of the system" refused InvalidRequest OpenFile "'initial_directory': <'/etc'>"
check "a title that is a number" refused InvalidRequest OpenFile "'title': <uint32 9>"
check "choosing a picture" open_with OpenFile "'title': <'Choose wallpaper'>, 'muted_title': <'Choose'>, 'primary_title': <'wallpaper'>, 'mime_types': <['image/png']>"
check "asks the user" next_is OpenFile "'muted_title': <'Choose'>" "'primary_title': <'wallpaper'>" "'application_id': <'bus'>"
check "the application can't answer" denied Unauthorized requester CompleteRequest '(ouas)' "('$request', 1, ['$files/sample.png'])"
check "a file outside" too_bad InvalidSelection "$work/outside.png"
check "a file of the user" complete "$files/sample.png"
check "is there" says "ok (1, " call requester GetStatus '(o)' "('$request',)"
check "for the application" takes sample.png
check "which can read it" holds_file $picture 8
check "once" denied UnknownRequest requester GetStatus '(o)' "('$request',)"
check "another request" open_with OpenFile
check "that is cancelled" call requester CancelRequest '(o)' "('$request',)"
check "says so" says "ok (2, " call requester GetStatus '(o)' "('$request',)"
check "and gives nothing" nothing_taken

# Kinds of files
file() { printf "$2" > "$files/$1"; head -c "${3:-90}" /dev/zero >> "$files/$1"; } # NAME START [ZEROS]
file sample.rpm '\xed\xab\xee\xdb\x03\x00'
check "a package" open_with OpenFile "'mime_types': <['application/x-rpm']>"
check "can be chosen" complete "$files/sample.rpm"
check "and arrives" takes sample.rpm
printf 'not an image' > "$files/wrong-type.txt"
check "a picture" open_with OpenFile "'mime_types': <['image/png']>"
check "isn't a text" too_bad InvalidSelection "$files/wrong-type.txt"
check "cancelling it" cancel
page='OggS\0\2\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\1\x1e'
file tagged.mp3 'ID3\4\0\0\0\0\0\0'
file plain.mp3 '\xff\xfb\x90\x64'
file vorbis.ogg "$page"'\1vorbis' 60
file opus.ogg "$page"'OpusHead' 60
file video.ogg "$page"'\x80theora' 60
file itunes.m4a '\0\0\0\x20ftypM4A '
file other.m4a '\0\0\0\x20ftypmp42'
file video.mp4 '\0\0\0\x20ftypmp42'
file text.mp3 'not a song not a song not a song' 0
sounds="'mime_types': <['audio/mpeg', 'audio/ogg', 'audio/mp4']>"
for name in tagged.mp3 plain.mp3 vorbis.ogg opus.ogg itunes.m4a other.m4a; do
    check "a sound" open_with OpenFile "$sounds"
    check "like $name" complete "$files/$name"
    check "arrives" takes $name
done
for name in video.ogg video.mp4 text.mp3; do
    check "a sound" open_with OpenFile "$sounds"
    check "isn't $name" too_bad InvalidSelection "$files/$name"
    check "cancelling it" cancel
done
printf 'BEGIN:VCARD\r\nVERSION:3.0\r\nFN:Ada\r\nEND:VCARD\r\n' > "$files/people.vcf"
printf '\xef\xbb\xbf\r\nbegin:vcard\r\nend:vcard\r\n' > "$files/old.vcf"
printf 'BEGIN:VCALENDAR\r\n' > "$files/days.vcf"
cards="'mime_types': <['text/vcard', 'text/x-vcard']>"
for name in people.vcf old.vcf; do
    check "contacts" open_with OpenFile "$cards"
    check "like $name" complete "$files/$name"
    check "arrive" takes $name
done
check "contacts" open_with OpenFile "$cards"
check "aren't a calendar" too_bad InvalidSelection "$files/days.vcf"
check "cancelling it" cancel
for type in 'image/p*' 'image/**' '*/png' image/; do
    check "$type is no type" refused InvalidRequest OpenFile "'mime_types': <['$type']>"
done
check "a source with a path" refused InvalidRequest OpenFile "'image_source': <'../outside'>"

# The gallery
from_gallery="'mime_types': <['image/*']>, 'image_sources': <true>, 'image_source': <'gallery'>"
mkdir "$files/Pictures"
cp outside.png "$files/Pictures/photo.png"
ln -s "$work/outside.png" "$files/Pictures/outside.png"
ln -s "$work" "$files/Pictures/outside-directory"
gallery() { call "${1:-backend}" ListGallery '(o)' "('$request',)"; }
token_of() { grep -oP "\('\K[^']*(?=', '$1', )" <<< "$reply"; } # NAME
open_item() { call backend OpenGalleryItem '(os)' "('$request', '$1')"; }
no_item() { denied InvalidSelection backend OpenGalleryItem '(os)' "('$request', '$1')"; }
complete_gallery() { call backend CompleteGalleryRequest '(ouas)' "('$request', 1, $(list_of "$@"))"; }
check "the gallery" open_with OpenFile "$from_gallery"
check "asks for it" next_is OpenFile "'image_source': <'gallery'>"
check "not for applications" denied Unauthorized requester ListGallery '(o)' "('$request',)"
check "has pictures" gallery
token=$(token_of photo.png)
check "only real ones" same "$reply" \
    "([('$token', 'photo.png', 'Pictures', 'image/png', '$files/Pictures/photo.png', $(stat -c %Y "$files/Pictures/photo.png"))], '')"
check "a name that isn't there" no_item forged-token
check "a preview" open_item "$token"
check "shows it" holds_file $picture 8
chosen=$request
check "another request" open_with OpenFile "'mime_types': <['image/*']>"
check "can't use the name" no_item "$token"
check "cancelling it" cancel
request=$chosen
check "choosing it" complete_gallery "$token"
check "gives it to the application" takes photo.png
check "read-only" says "error " ask write 0 forbidden
check "a gallery" open_with OpenFile "'mime_types': <['image/*']>"
gallery > /dev/null
token=$(token_of photo.png)
cp outside.png "$files/Pictures/replacement.png"
mv "$files/Pictures/replacement.png" "$files/Pictures/photo.png"
check "a replaced picture can't be seen" no_item "$token"
check "or chosen" denied InvalidSelection backend CompleteGalleryRequest '(ouas)' "('$request', 1, ['$token'])"
check "cancelling it" cancel

# Albums, with photos that know when they were taken
photo()
{
    mkdir -p "$(dirname "$files/$1")"
    printf '\xff\xd8\xff\xe1\0\x48Exif\0\0II*\0\x08\0\0\0\x01\0\x69\x87\x04\0\x01\0\0\0\x1a\0\0\0\0\0\0\0\x01\0\x03\x90\x02\0\x14\0\0\0\x2c\0\0\0\0\0\0\0%s\0\xff\xd9' \
        "2021:06:05 10:11:12" > "$files/$1"
}
expected="'photo.png', 'Pictures'"$'\n'
while IFS='|' read -r folder album; do
    name=$(tr -d . <<< "${folder//\//-}").jpg
    photo "$folder/$name"
    expected+="'$name', '$album'"$'\n'
done <<'END'
Downloads|Downloads
Documents|Documents
Documents/Trips|Trips
AndroidData/DCIM|Camera
AndroidData/Pictures|Android pictures
AndroidData/Download|Android downloads
.DataLocation/Applications/com.openwave.photos/Data/Gallery/Images/0a|Selected photos
END
for name in Pictures/.hidden/a Downloads/Android/b Music/c AndroidData/Android/d Pictures/.unlisted; do
    photo $name.jpg
done
printf 'not a photo' > "$files/Pictures/notes.txt"
mkfifo "$files/Pictures/pipe.jpg"
library='{"favourites": ["x"], "albums": []}'
printf '%s' "$library" > "$files/.DataLocation/Applications/com.openwave.photos/Data/Gallery/library.json"
check "the whole gallery" open_with OpenFiles "$from_gallery"
check "has" gallery
check "every photo in its album, and nothing else" same "$(grep -oP "\('[^']*', \K'[^']*', '[^']*'(?=, 'image)" <<< "$reply" | sort)" "$(sort <<< "${expected%$'\n'}")"
check "what the gallery remembers" same "${reply: -$((${#library} + 3))}" "'$library')"
check "and when they were taken" same "$(grep -o "$(date -d '2021-06-05 10:11:12' +%s))" <<< "$reply" | wc -l)" 7
check "two of them" complete_gallery "$(token_of AndroidData-DCIM.jpg)" "$(token_of Downloads.jpg)"
check "arrive" takes AndroidData-DCIM.jpg Downloads.jpg
rm -r "${files:?}"/{Downloads,Documents,AndroidData,Music,.DataLocation,Pictures/{.hidden,.unlisted.jpg,notes.txt,pipe.jpg}}

# Android's folders
android=$files/AndroidData camera=$files/AndroidData/DCIM/Camera
mkdir -p "$camera"
cp outside.png "$camera/shot.png"
printf 'not an image' > "$camera/note.txt"
ln -s "$work" "$camera/outside"
ln -s "$work/outside.png" "$camera/outside.png"
mkfifo "$camera/pipe.png"
folder() { call backend ListFolder '(os)' "('$request', '$1')"; }
no_folder() { denied "$1" "${3:-backend}" ListFolder '(os)' "('$request', '$2')"; }
check "a picture" open_with OpenFile "'mime_types': <['image/*']>"
check "applications can't look" no_folder Unauthorized "$android" requester
check "Android's folder" folder "$android"
check "has one inside" same "$(sed 's/[0-9]*, [0-9]*)/SIZE)/g' <<< "$reply")" "([('DCIM', true, false, SIZE)],)"
check "the camera" folder "$camera"
check "has two files" same "$(grep -oP "\('[^']*', [a-z]*, [a-z]*, [0-9]*" <<< "$reply" | sort)" "('note.txt', false, false, 12
('shot.png', false, true, $(stat -c %s "$camera/shot.png")"
for name in "$files" "$files/Pictures" "$android/.." "$android/../Pictures" "$android/DCIM/./Camera" "$android/" "${android}x" "$camera/outside" "$work" AndroidData; do
    check "not ${name#"$work"}" no_folder InvalidSelection "$name"
done
check "a picture of the camera" complete "$camera/shot.png"
check "then it can't be looked at" no_folder PermissionDenied "$android"
check "it arrives" takes shot.png
check "saving a file" open_with SaveFile "'suggested_filename': <'new.txt'>"
check "isn't for these folders" no_folder PermissionDenied "$android"
check "cancelling it" cancel
check "choosing a folder" open_with SelectDirectory
check "isn't either" no_folder PermissionDenied "$android"
check "cancelling it" cancel
rm -r "${files:?}/AndroidData"

# Saving
check "saving a file" open_with SaveFile "'suggested_filename': <'new.txt'>"
check "here" complete "$files/new.txt"
call requester TakeResult '(o)' "('$request',)" > /dev/null
check "can be written" ask write 0 "saved through grant"
check "has it" same "$(< "$files/new.txt")" "saved through grant"
check "belongs to the user, and nobody else" same "$(stat -c '%u %a' "$files/new.txt")" "$(id -u) 600"
downloads=$files/Downloads
download="'initial_directory': <'$downloads'>, 'suggested_filename': <'download.bin'>"
check "a download" open_with SaveFile "$download"
check "makes the folder" same "$(stat -c '%u %a' "$downloads")" "$(id -u) 700"
check "there" complete "$downloads/download.bin"
call requester TakeResult '(o)' "('$request',)" > /dev/null
check "is saved" ask write 0 download
for copy in 2 3; do
    check "the same again" open_with SaveFile "$download"
    check "at the same place" complete "$downloads/download.bin"
    check "gets another name" takes "download ($copy).bin"
    check "and content" ask write 0 copy
    check "is there" same "$(< "$downloads/download ($copy).bin")" copy
done
check "the first one stays" same "$(< "$downloads/download.bin")" download
mv "$downloads" "$files/kept"
ln -s "$work" "$downloads"
check "no downloads through a link" refused InvalidRequest SaveFile "'initial_directory': <'$downloads'>, 'suggested_filename': <'escape.bin'>"
check "nothing went there" absent escape.bin
rm "$downloads"

# More than one, and folders
cp outside.png "$files/second.png"
check "two files" open_with OpenFiles "'mime_types': <['image/png']>"
check "chosen" complete "$files/sample.png" "$files/second.png"
check "arrive" takes sample.png second.png
check "a folder" open_with SelectDirectory
check "chosen" complete "$files"
call requester TakeResult '(o)' "('$request',)" > /dev/null
check "is one" says "ok folder" ask kind 0

# Programs that go away
connect passing > /dev/null
call passing OpenFile '(a{sv})' '({},)' > /dev/null
gone=${reply:2:-3}
check "a request" says "$gone" call backend NextRequest
disconnect passing > /dev/null
check "ends with its application" until_true not says "$gone" call backend NextRequest
check "a request" open_with OpenFile
disconnect backend > /dev/null
check "fails without somebody to ask" until_true says "ok (3, " call requester GetStatus '(o)' "('$request',)"
check "and says why" says "backend closed" call requester GetStatus '(o)' "('$request',)"
check "nothing bad was logged" lacks portal.log CRITICAL
finish
