# r11s-camera

A small Qt6 camera app for the OPPO R11s (SDM660) running mainline Linux
(`S5K2P7` sensor + `AK7374` VCM).

The mainline `libcamera` simple pipeline + `ipa_soft_simple` has no
autofocus and no lens controls, so this app talks to the V4L2 devices
directly:

* `/dev/video0` — S5K2P7 RAW10 (`SGBRG10P` = `pGAA`, 2320x1744, stride 2904)
* `s5k2p7 4-002d` subdev — exposure / analogue gain controls
* `ak7375 4-000c` subdev — VCM `focus_absolute` (0..4095)

It holds the VCM subdev open for its whole lifetime so the `ak7375`
driver's runtime-PM suspend does not rewind the lens to 0.

## Features

* live preview: half-res GBRG demosaic, gray-world AWB, 1%/99% auto
  levels, AGC on exposure/gain, rotated 90 deg clockwise (upright)
* **AF**: contrast sweep over `focus_absolute` (coarse step 256, then
  fine step 64 around the best), sharpness = mean |gradient| of the
  2x2-averaged luma over the centre of the frame
* **Shoot**: full-res bilinear GBRG demosaic, rotate, save JPEG to
  `~/图片/r11s_<timestamp>.jpg` (QStandardPaths PicturesLocation)

## Build (on the phone)

```
cmake -S camera-app -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C build
install -m755 build/r11s-camera /usr/local/bin/r11s-camera
```

Requires `qt6-base` (Widgets) and `media-ctl` (v4l-utils). A desktop
entry is installed as `/usr/share/applications/r11s-camera.desktop`.

## Known limitations

* AWB is plain gray-world; scenes dominated by one colour can get a
  slight cast (add a CCM / better AWB later).
* `--test` runs AF + shoot headless (for debugging under
  `QT_QPA_PLATFORM=offscreen`).
