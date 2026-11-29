# Kernel port notes

## Display
- R11s uses an OPPO 1080x2160 AMOLED panel over DSI command mode.
- `fbcon=rotate:2` is required; the boot menu and framebuffer UI draw rotated.

## Audio
- ALSA UCM profile for card `oppor11s` / `oppo-r11s` lives in
  `r11s-dualboot`/`r11s-rootfs` (routing: `SEC_MI2S_RX Audio Mixer MultiMedia1`,
  `SPK DAC`, `Amp Input Left`).

## Battery
- Two power supplies are exposed: `bq27441-0` (real gauge) and `qcom-battery`
  (PM660 FG, bogus values). Prefer `bq27441-0` in userspace.

## GPU
- Adreno 512 (freedreno, FD512). Firmware needs
  `/lib/firmware/qcom/a530_pm4.fw`, `a530_pfp.fw`, `a512_zap.{mdt,b00,b01,b02,elf}`.
- A fault guard parks firmware and a reload script triggers `load_gpu()` via a
  fresh DRM open (see r11s-dualboot / r11s-rootfs).

## Known gaps
- Camera: CAMSS/CCI probe works, IMX398 has no mainline V4L2 subdev driver yet.
- Bluetooth: WCN399x firmware loads but HCI power-on fails; DTS regulator fix
  still needed.
