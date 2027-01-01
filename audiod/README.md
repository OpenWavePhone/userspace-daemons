# OpenWave audio

`audiod` publishes `org.openwave.Audio` on the system bus for volume and output
state. The PipeWire changes it relies on are in `patches/pipewire/`.

`/etc/alsa/conf.d/99-openwave-pipewire.conf` activates the installed PipeWire
ALSA configuration. ALSA playback connects to appd's existing playback socket;
isolated applications do not need access to `/dev/snd`. Capture remains denied
by the existing server policy. The configuration reuses PipeWire's installed
ALSA definitions from commit `fd60e04525f3a04d90bf50085222e0cc9139b4a4`.

## System sounds

The sounds live in `/System/Sounds`:

| Folder | Installed by | What it is for |
| --- | --- | --- |
| `ringtone` | Phone | Incoming calls |
| `notification` | Ocean | `Default` plays for anything that asks for attention by itself |
| `ui` | Ocean | Lock, unlock, screenshot and volume key |

`audiod` only plays them. Phone's code decides when to ring and Ocean decides about the
rest, through three methods that only the current shell and root may call:

| Method | What it does |
| --- | --- |
| `PlaySound("ui/lock")` | Plays a sound once |
| `StartRinging()` | Repeats the chosen ringtone until it is stopped or the caller leaves the bus |
| `StopRinging()` | Stops it |

A sound is a 16-bit WAV file with one or two channels, named without `.wav`. The same sound
twice within 80 ms plays once, at most four play together, and the volume key is silent
while music plays. The sounds do not count as `Playing` in `GetState`.
`scripts/openwave-tool make-sounds` in the OpenWave OS tree makes the ones in `ui`.

## Ringtones

`/System` is read-only, so ringtones that people add are kept in
`/Data/System/Sounds/ringtone`, and the name of the chosen one in
`/Data/System/Sounds/chosen-ringtone`. Without a choice, the first one in
`/System/Sounds/ringtone` rings, or else the first added one.

Settings turns an MP3, Ogg or M4A file into a WAV file and hands over the result, so
`audiod` never reads the original. It checks the WAV file again before it saves it. Only
Settings and root may call these:

| Method | What it does |
| --- | --- |
| `GetRingtones()` | Gives the chosen name, and every name with whether it was added |
| `AddRingtone(name, wav)` | Saves a ringtone and gives the name it got, for example `Song 2` if `Song` was taken |
| `RemoveRingtone(name)` | Deletes an added ringtone |
| `ChooseRingtone(name)` | Makes it the one that rings |
| `PreviewRingtone(name)`, `StopPreview()` | Plays it once, unless the phone is ringing |

`RingtonesChanged` is sent after each change. There can be 50 added ringtones.

## QEMU playback

The reference kernel and Waydroid kernel build VirtIO sound and ALSA into
the kernel. QEMU loads the resulting `bzImage` separately from the root
filesystem. In the guest, `cat /proc/asound/cards` shows whether the driver
registered the card. The udev sound rule grants the audio group access to
the PCM and control nodes and marks the card initialized for WirePlumber.

PipeWire creates its session socket with group write permission.
systemd starts `audiod` as `root:ocean` and restarts it after any exit so it
reconnects after a server restart. The system bus and `audiod` only let the
current shell call `SetVolume`; the record that identityd keeps says which
process that is.

To check both device discovery and the selected output in the guest, run
`gdbus call --system --dest org.openwave.Audio --object-path /org/openwave/Audio --method org.openwave.Audio1.GetState`
and inspect `DefaultSink`.
