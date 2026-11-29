# Bluetooth (WCN3990 over UART) — current state

## Hardware / DT

- WCN3990 connected to `serial@c1af000` (BLSP2 UART) with `qcom,wcn3990-bt`.
- Vendor DTB (extracted from the stock boot image) supplies:
  `vddxo` (1.8 V), `vddrf` (1.3 V), `vddch0` (3.3 V), `vddio` (1.8 V),
  `max-speed = 3200000`.
- Our r11s DTS inherits the same node from `sdm660-xiaomi-jason.dts`; the
  voltages match the vendor DTB.

## Firmware

`/lib/firmware/qca/crbtfw21.tlv` + `crnv21.bin` (needed; without them the
driver retries the probe later, which changes the init ordering).

## What works

- QCA firmware download completes: `QCA setup on UART is completed`,
  `AOSP extensions version v0.96`.
- No UART errors; the controller answers HCI/VSE commands during setup.

## What does not work

- `bluetoothctl power on` fails, `btmgmt info` reports **0 controllers**.
- `/sys/class/bluetooth/hci0/` contains only
  `device power reset rfkillN subsystem uevent` — no `address`, `type`,
  `features`, i.e. the hci device never finishes registering with the HCI core
  (`mgmt` never gets the index).
- No `Can't register HCI device` error is printed, so the probe either returns
  early (`HCI_UART_INIT_PENDING`) or `hci_register_dev()` is not reached.

## Reproduced variants

| Setup | Result |
|---|---|
| firmware only from rootfs (first probe fails, deferred probe retries) | hci0 unregistered, `QCA preshutdown_cmd failed (-56)` |
| firmware in initramfs (single clean probe) | setup completes, still unregistered |

Dynamic debug (`hci_qca.c`, `hci_serdev.c`, `hci_core.c`, `mgmt.c`) shows the
VSE command traffic and `sending power pulse c0`, but no registration paths.

## Next probes

1. Enable `HCI_UART_INIT_PENDING` tracing in `hci_serdev.c` and log the return
   value of `hci_uart_register_device_priv()` in `qca_serdev_probe()`.
2. Check whether `hdev->dev_type` is set to `HCI_PRIMARY` (unconfigured devices
   are not exposed through mgmt the same way).
3. Compare with the vendor kernel's `hci_qca` (the stock boot image contains
   the vendor kernel; decompiling it would reveal the exact init sequence and
   any OPPO-specific GPIO/regulator handling).
