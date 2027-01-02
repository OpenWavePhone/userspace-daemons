# OpenWave userspace daemons

The low-level system services of [OpenWave OS](https://github.com/OpenWavePhone/openwave-os).

## Daemons

| Folder | Programs | What it does |
| --- | --- | --- |
| `androidd` | `openwave-android-agent` | Starts, stops and clears Android support for Settings |
| `appd` | `appd`, `openwave-launch`, `openwave-namespace-keeper` | Finds, launches and sandboxes applications |
| `audiod` | `audiod` | Volume, audio output state and system sounds |
| `camerad` | `camerad` | The camera: the live picture for applications, and the pictures they take |
| `connectivityd` | `connectivityd` | Wi-Fi, Bluetooth and the device name |
| `contactsd` | `contactsd` | The contacts: the database, photos, vCards and the names for numbers |
| `logger` | `loggerd`, `loggerctl`, `diagbridge`, `diagshell` | Collects and reads system logs, and gives a sandboxed diagnostic shell |
| `openwave-portal` | `openwave-portal` | OpenWave's file chooser and screenshot portal |
| `permissiond` | `permissiond` | Application permissions |
| `powerd` | `powerd` | Restart and shut down |
| `promptd` | `promptd` | System dialogs |
| `timed` | `timed` | System time zone |
| `wallpaperagentd` | `wallpaperagentd` | The current wallpaper |
| `xdg-desktop-portal-openwave` | `xdg-desktop-portal-openwave` | The XDG desktop Settings portal |

## Building

These daemons build inside an OpenWave OS tree, where this repository is the
`userspace/daemons` submodule. They use the tree's SDK, configuration files and
shared sources, so a clone of this repository on its own does not build.

In the OpenWave OS tree, follow its `README.md` to fetch the sources and configure
the build. This builds the daemons along with the system apps:

```sh
./build-openwave -C out/openwave userspace
```

To build only the daemons once the SDK is installed:

```sh
source env.sh --build
make -C userspace/daemons
make -C userspace/daemons install DESTDIR=/path/to/stage
```

One daemon builds on its own with `make -C userspace/daemons/powerd`. Output goes
to `out/daemons-<target>`; set `DAEMONS_BUILD` to use another folder. The path of
the OpenWave tree must not contain spaces.

## License

LGPL version 3 with an attribution requirement; see `NOTICE`, `COPYING.LESSER`
and `COPYING`.
