# R11S mainline kernel

Source for the mainline Linux port running on the OPPO R11st (R11s series,
Snapdragon 660).

- Version: **7.2.3**, local string `7.2.3-sdm660-NanoTurtle`
- Built as `(nt@911plus)` with clang 23.1.5 / LLD 23.1.5
- Device trees: `dts/sdm660-oppo-r11s*.dts*`
- Config: `configs/r11s_defconfig` (derived from the running `.config`)

## Hardware support

| Feature | Status | Details / Notes |
|---|---|---|
| Display | ✅ Working | 1080×2160 AMOLED 60 Hz (`samsung,sofeg01-s`, DRM/MSM) |
| Touchscreen | ✅ Working | Synaptics RMI4 (`syna,rmi4-i2c`) |
| GPU (3D/Wayland) | ✅ Working | Adreno 512 / Freedreno (`FD512`), 588 MHz devfreq (`performance`) |
| CPU Freq Scaling | ✅ Working | OSM + `cpufreq-dt` (`schedutil`), Silver 1.84 GHz / Gold 2.21 GHz ([docs/cpufreq.md](docs/cpufreq.md)) |
| Wi-Fi | ✅ Working | WCN3990 (`ath10k_snoc`) |
| Audio | ✅ Working | ADSP + TFA9890 speaker + AK4376 headphone + internal mic |
| Battery & Charging | ✅ Working | BQ27441 fuel gauge + PM660 FG/charger |
| Rear Main Camera | ✅ Working | Samsung S5K2P7 16MP (`2320x1744` GBRG RAW10) + AK7374 VCM AF (`asahi-kasei,ak7375`) + 128 MiB CMA + EXIF ([docs/camera.md](docs/camera.md)) |
| UEFI Boot (6 GB RAM) | ✅ Working | `CONFIG_EFI_STUB=y` + `edk2-msm` + `systemd-boot`, full `MemTotal: 5501920 kB` ([r11s-uefi](https://github.com/NanoTurtle1145/r11s-uefi)) |
| Dual-Boot & Waydroid | ✅ Working | Arch Linux ARM + Debian 13 on shared `userdata` ([r11s-dualboot](https://github.com/NanoTurtle1145/r11s-dualboot)); `binderfs` enabled for Waydroid |
| Modem / Baseband | ⚠️ Partial | MSS remoteproc boots, QMI/QRTR works and sets `online`, but SIM returns `no-atr-received` and mainline lacks SDM660 IPA 2.6-lite / `rmnet` ([docs/modem.md](docs/modem.md)) |
| Suspend / Sleep | ⚠️ Partial | `s2idle` fails to wake (sleep targets masked); screen-off idle works |
| Bluetooth | ❌ Not working | WCN3990 UART firmware loads (`QCA setup on UART is completed`), but `hci0` does not finish `mgmt` registration ([docs/bluetooth.md](docs/bluetooth.md)) |
| Fingerprint | ❌ Not working | Goodix 5288 relies on QSEE TEE / `libQSEEComAPI.so` ([docs/fingerprint.md](docs/fingerprint.md)) |
| Secondary Rear & Front Cameras | ❌ Not working | S5K2T7 / IMX371 not yet adapted |

## Releases & source tarball

Latest release: [v7.2.3-r11s-camera](https://github.com/NanoTurtle1145/r11s-kernel/releases/tag/v7.2.3-r11s-camera)
(`boot-s5k2p7-v6.img`, `r11s-camera`, `r11s-camera-modules.tar.gz`,
`r11s-kernel-src-2026.12.15.tar.zst`).

Earlier source release [v7.2.3-r11s](https://github.com/NanoTurtle1145/r11s-kernel/releases/tag/v7.2.3-r11s):

```
r11s-kernel-7.2.3-Nan5heng-src.tar.zst
```

```sh
tar --zstd -xf r11s-kernel-7.2.3-Nan5heng-src.tar.zst
cd r11s-kernel-7.2.3-Nan5heng
./build.sh
```

## Diff against the vendor tree

The port is based on mainline 7.2.3 with R11s-specific additions:

- `arch/arm64/boot/dts/qcom/sdm660-oppo-r11s.dts` (+ -r11st variant): board
  description built on top of `sdm660-xiaomi-jason.dts`
- display panel, touch (RMI4 `syna,rmi4-i2c`), audio (MI2S + PM660 codec),
  battery (BQ27441 + PM660 FG), WiFi/BT (WCN3990), Adreno 512,
  rear main camera (`s5k2p7` + AK7374 VCM via `ak7375` + 128 MiB CMA),
  OSM cpufreq (`cpufreq-dt`)
- kernel config: `CONFIG_ANDROID_BINDER_IPC=y`, `CONFIG_ANDROID_BINDERFS=y`,
  `CONFIG_BINDER_DEVICES="binder,hwbinder,vndbinder"`, `CONFIG_EFI_STUB=y`,
  `CONFIG_DRM_MSM=y`, `CONFIG_DRM_FBDEV_EMULATION=y`, `CONFIG_RMI4_*`,
  `CONFIG_KEXEC=y`, `CONFIG_ARM64_VA_BITS_48=y`

## Boot image

The R11s boots the kernel as an Android boot image (`Image.gz` + appended DTB).
Use `r11s-dualboot/initramfs/pack-bootimg.py` (or any `mkbootimg`) with:

```
--kernel Image.gz --ramdisk initrd.img --header boot-header.bin
cmdline: console=tty0 console=ttyMSM0,115200n8 earlycon=msm_serial_dm,0xc170000
         loglevel=7 panic=10 fbcon=rotate:2 log_buf_len=8M
```

For the UEFI path the uncompressed `Image` is booted by systemd-boot together
with `sdm660-oppo-r11s.dtb` and the same initramfs.

## Companion repositories

- [r11s-uefi](https://github.com/NanoTurtle1145/r11s-uefi) — edk2-msm UEFI
  firmware port (full 6 GB RAM)
- [r11s-dualboot](https://github.com/NanoTurtle1145/r11s-dualboot) — initramfs
  boot menu, dual-boot scripts, UEFI (edk2-msm) patches, boot-system switcher
- [r11s-rootfs](https://github.com/NanoTurtle1145/r11s-rootfs) — Debian/Arch
  rootfs setup and customization
