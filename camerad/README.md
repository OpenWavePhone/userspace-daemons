# OpenWave camera service

`camerad` is the only program that opens a camera. Applications get its pictures from `org.openwave.Camera` on the system
bus, usually through the SDK's [`libopenwave-camera`](https://github.com/OpenWavePhone/sdk/tree/main/libopenwave-camera).

It supports cameras that Linux knows as `/dev/video*` and that send YUYV, NV12 or MJPEG, such as USB cameras. The camera
chips of phones need more than that, and aren't supported yet. Neither are video, autofocus and the flash.

## Permission

The service adds the permission `camera` with `org.openwave.camera.json`, which is installed in
`/etc/openwave/permissions.d`. permissiond asks the user, and `camerad` asks permissiond again whenever a view is opened or
a picture is taken. Only one application uses a camera at a time. The newest one gets it, and the other one's view ends.

## The view

`Open` returns two descriptors. One is memory with four places for pictures, which the application can only read. The other
is a socket: the service says which place has a new picture, and the application says which one it is done with. So no
picture is copied on the bus, and a slow application loses pictures instead of slowing down the camera. When the
application closes the socket or ends, the camera is turned off.

## Pictures

`TakePicture` uses the camera's largest size for stills, crops the picture to the wanted shape and zoom, and saves it as
`Pictures/Camera/IMG_date_time.jpg` in the user's home folder, where Gallery finds it. The application gets the file's name
and a descriptor to read it.

Only the Camera application may list and open the pictures in that folder, and move them to the Trash. The service asks
appd which application is calling.

## Files

| File | What it does |
| --- | --- |
| `main.c` | The bus interface, permissions and the one open view |
| `device.c` | Video4Linux |
| `choose.c` | Picks the sizes for the view and for pictures |
| `picture.c` | Converts, brightens, crops and compresses |
| `album.c` | The folder with the pictures |

`tests/test-camerad.sh` starts the service on a bus of its own with a camera that is only pretended. It never opens a real
one.
