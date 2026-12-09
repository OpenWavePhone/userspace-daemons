# OpenWave audio

`audiod` publishes `org.openwave.Audio` on the system bus for volume and output
state. The PipeWire changes it relies on are in `patches/pipewire/`.

`/etc/alsa/conf.d/99-openwave-pipewire.conf` activates the installed PipeWire
ALSA configuration. ALSA playback connects to appd's existing playback socket;
isolated applications do not need access to `/dev/snd`. Capture remains denied
by the existing server policy. The configuration reuses PipeWire's installed
ALSA definitions from commit `fd60e04525f3a04d90bf50085222e0cc9139b4a4`.

## QEMU playback

The reference kernel and Waydroid kernel build VirtIO sound and ALSA into
the kernel. QEMU loads the resulting `bzImage` separately from the root
filesystem. In the guest, `cat /proc/asound/cards` shows whether the driver
registered the card. The udev sound rule grants the audio group access to
the PCM and control nodes and marks the card initialized for WirePlumber.

PipeWire creates its session socket with group write permission.
systemd starts `audiod` as `root:ocean` and restarts it after any exit so it
reconnects after a server restart. The system bus and `audiod` authorize Ocean's
`SetVolume` call using the session account and the shell's SELinux label.

To check both device discovery and the selected output in the guest, run
`gdbus call --system --dest org.openwave.Audio --object-path /org/openwave/Audio --method org.openwave.Audio1.GetState`
and inspect `DefaultSink`.
