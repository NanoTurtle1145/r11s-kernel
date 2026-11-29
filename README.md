# R11S mainline kernel

Source for the mainline Linux port running on the OPPO R11s / R11st (R11st,
Snapdragon 660).

- Version: **7.2.3**, local string `7.2.3-sdm660-NanoTurtle`
- Built as `(nt@911plus)` with clang 23.1.5 / LLD 23.1.5
- Device trees: `dts/sdm660-oppo-r11s*.dts*`
- Config: `configs/r11s_defconfig` (derived from the running `.config`)

## Source tarball

The full source tree (build artifacts removed) is published as a release asset:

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
  battery (BQ27441 + PM660 FG), WiFi/BT (WCN3990), Adreno 512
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

- [r11s-dualboot](https://github.com/NanoTurtle1145/r11s-dualboot) — initramfs
  boot menu, dual-boot scripts, UEFI (edk2-msm) patches, boot-system switcher
- [r11s-rootfs](https://github.com/NanoTurtle1145/r11s-rootfs) — Debian/Arch
  rootfs setup and customization
