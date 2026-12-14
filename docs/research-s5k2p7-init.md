# S5K2P7 init / MIPI bring-up research (OPPO R11s, SDM660)

Date: 2026-12-14. Scope: why our `drivers/media/i2c/s5k2p7.c` sensor accepts I2C but emits no
MIPI, and what to write next. Offline research only; no kernel tree changes were made.

## 0. TL;DR

1. **We are missing the OPPO/Exynos "Global" init sequence.** The OPPO vendor library is *not*
   "mode tables only": it contains the common init at `.data` file offset `0x9484` (page-select +
   standby, 2 entries) and `0x15014` (38 entries from `0x6214=0x7971` to `0x31fa=1`). This is
   effectively identical to the Samsung Exynos `sensor_2p7sq_setfile_A_Global[]` sequence.
   Our driver currently writes the MediaTek `init1+init2` instead, which contains a different
   set of registers (TNP firmware, `0x0b00/0x0b04/0x0b08/0x3060/0x307c`, ...) and **none** of
   the OPPO analog/readout writes `0xf51a, 0x3256, 0x3274, 0x35aa, 0x35ce, 0x3276, 0x35ac,
   0x35d0, 0x3092, 0x3088, 0x3816, 0x3818, 0x37de, 0x31fa`. This is the most likely reason
   the sensor never leaves its idle state, even though PLL/geometry registers read back.
2. **Page bug at stream-on:** `s5k2p7_start_streaming()` writes `0x6028=0x4000` and then applies
   the whole mode table while page `0x4000` is selected. Both the MTK driver and the
   OPPO/Exynos S5K2P7SQ setfiles apply the mode table with **page `0x2000`** selected.
   `0x4000` is used only for `0x3098/0x30c0` and the final `0x0100=1`. This is a concrete bug
   in our current source, independent of which mode table is used.
3. **`0x0005` is the frame counter, not a stream-off status.** Exynos reads
   `0x0002` as revision, `0x0005` as `frame_count`, `0x0100` as `mode_select`. MTK's
   `check_streamoff()` polls `0x0005 == 0xFF` after stream-off, which is an MTK-specific
   convention and should not be used as a "sensor is streaming" test. Verify by reading
   `0x0005` repeatedly (30–50 ms apart): it must change/increment if the sensor is running.
4. **The OPPO 2320x1744 table is T2 at file `0xc4d88` (55 entries) and is NOT the MTK preview
   table.** It differs in ~20 registers (`0x030e`, `0x0340`, `0x0900`, `0x300a`, `0x30d4`,
   `0x30d8`, `0x304c`, `0x3056`, `0x31b0`, `0x31d2`, `0x37c0/0x37c2`, `0xf440`, `0xf47c`,
   `0x0400/0x0404`, ...). See §4.
5. **PLL / link-freq mismatch:** with 24 MHz MCLK the MIPI rate is
   `2 * 24 MHz * (0x030e) / (0x030c)`.
   * OPPO T2 (`0x030e=0x71`): **678 MHz DDR, 1356 Mbps/lane** → `link_freq = 678000000`.
   * MTK preview (`0x030e=0x7c`): **744 MHz DDR, 1488 Mbps/lane** → `link_freq = 744000000`.
   * Our driver uses `738000000` (matches neither). Fix it to match the table used.
6. The "small tables" `0x6028=0x4000, 0x3098=0x0164, 0x30c0=0x0300` (A) and
   `0x6028=0x4000, 0x3098=0x0064, 0x30c0=0x0000` (B) are mode/dual-cam controls.
   Exynos writes `0x3098=0x0164, 0x30c0=0x0300` in **every** S5K2P7SQ mode, so variant A is
   the one to use; B looks like the disabled/alternate variant. `0x3098/0x30c0` are not the
   main MIPI gate (all normal mode tables in Exynos include them), but we do need them on the
   correct page.

---

## 1. Sources

Primary (new, non-MTK, working S5K2P7SQ drivers):

* Samsung Exynos 5/7/8 series `is-cis-2p7sq` driver (S5K2P7SQ, 26 MHz MCLK; setfile A/B,
  PLL data, stream-on/off, init dump):
  <https://github.com/devhunter1/android_kernel_samsung_s5e8535/tree/lineage-24.0/drivers/media/platform/exynos/camera/sensor/module_framework/cis>
  * `is-cis-2p7sq-setA.h` — Global + 4640x3488/4608x3456/.../2304x1728/1152x864 tables,
    `sensor_2p7sq_pllinfo_*`.
  * `is-cis-2p7sq-setB.h` — alternate Global + 4640x3488.
  * `is-cis-2p7sq.c` — `sensor_2p7sq_cis_init` (reads `0x0002/0x0005/0x0100`),
    `sensor_2p7sq_cis_stream_on/off`, group-hold `0x0104`, binning `0x0900/0x0901`.
  * `is-device-module-2p7sq.c` — module/power config.
* Galaxy S10 (Exynos 9820) copy of the same driver (useful cross-check; setfiles identical):
  <https://github.com/Impalabs/resources/tree/master/SM-G973F_QQ_Opensource/drivers/media/platform/exynos/fimc-is2/sensor/module_framework/cis>
  (`fimc-is-cis-2p7sq-setA.h`, `fimc-is-cis-2p7sq.c`).
* Upstream S5K3T2 driver (same Samsung page/indirect-access idiom, `0x6028/0x602a/0x6f12`):
  <https://patchew.org/linux/20260923-upstream-s5k3t2-v2-0-04ffda3350c1@proton.me/>
  Note: S5K3T2 uses the *opposite* page convention (normal page `0x4000`, indirect `0x2000`),
  so page roles are sensor-specific. Don't copy the page values blindly.
* CAF `sensor_lib.h` (to decode the OPPO mm-camera sensor library):
  <https://github.com/Sushrut1101/android_vendor_qcom_proprietary/blob/master/mm-camerasdk/sensor/includes/sensor_lib.h>
  and the older SDK 2.12 header with `struct sensor_id_info_t` without embedded settings:
  <https://github.com/meizucustoms/libmmcamera_s5k3p8sp03/blob/master/includes/sensor_lib.h>
* MediaTek S5K2P7 reference used by our driver (same as `/tmp/s5k2p7_mtk.c`):
  <https://github.com/oppo-source/android_kernel_oppo_mt6779/blob/oppo/mt6779_s_12.1_f19_pro/drivers/misc/mediatek/imgsensor/src/common/v1/s5k2p7_mipi_raw/s5k2p7mipiraw_Sensor.c>
  Also `AgentFabulous/begonia`, `NotKit/kernel-4.4-alps`, `oppo-source/A5S-8.1-kernel-source`
  carry the same MediaTek driver (no new information; TNP firmware + MTK preview table).
* LG V20 / LS997 kernels: only the OIS driver is named `s5k2p7`; the actual sensor
  configuration lives in userspace sensor libraries, not in the kernel. No usable S5K2P7
  kernel setfile was found there.

Local artifacts analysed:

* `/home/nt/项目/r11s-mainline/src/port-723/R11S-7.2.3-sdm660-Nan5heng/drivers/media/i2c/s5k2p7.c`
* `/tmp/s5k2p7_mtk.c`
* `/home/nt/项目/r11s-kernel-publish/vendor-camera/s5k2p7/libmmcamera_s5k2p7sq.so`
  (ELF32 ARM; `.data` vaddr `0x5000`, file offset `0x4000`; `sensor_open_lib()` returns
  `0x5008` = start of `sensor_lib_t`, i.e. `sensor_name` at file offset `0x4008`).
* `/home/nt/项目/r11s-kernel-publish/vendor-camera/oppo-17011/17011-sdm660-camera-sensor-mtp.dtsi`
  (`eeprom4 = s5k2p7sq_cat24c64`, camera@0 -> csiphy0/csid0/cci-master 0, reset gpio48,
  vdig pm660l gpio4, vana tlmm50, vaf tlmm1, MCLK0 24 MHz).

---

## 2. What `0x0005` (and `0x0002`, `0x0100`) mean

From `is-cis-2p7sq.c` (both s5e8535 and S10 copies):

```c
cis->ixc_ops->read16(client, 0x0000, &data16);
pr_err("[SEN:DUMP] model_id(%x)\n", data16);
cis->ixc_ops->read8(client, 0x0002, &data8);
pr_err("[SEN:DUMP] revision_number(%x)\n", data8);
cis->ixc_ops->read8(client, 0x0005, &data8);
pr_err("[SEN:DUMP] frame_count(%x)\n", data8);
cis->ixc_ops->read8(client, 0x0100, &data8);
pr_err("[SEN:DUMP] mode_select(%x)\n", data8);
```

So:

| reg | Exynos name | notes |
| --- | --- | --- |
| `0x0000` | model_id | 16-bit `0x2107` (two 8-bit regs `0x0000=0x21`, `0x0001=0x07`) |
| `0x0002` | revision_number | read-only; **do not** treat OPPO's apparent `0x0002=0` as a real init write (see §3) |
| `0x0005` | frame_count | likely increments while the sensor runs |
| `0x0100` | mode_select | `0x00` standby, `0x01` streaming (8-bit write) |

MediaTek's `check_streamoff()` (in `/tmp/s5k2p7_mtk.c`) waits for `0x0005 == 0xFF` after
stream-off, which is an MTK-specific convention and contradicts the Exynos meaning. It is
probably a leftover from another sensor/MTK firmware. **Do not use `0x0005 == 0xFF` to decide
whether our sensor streams.**

Recommended verification (cheap, decisive):

1. After writing `0x0100=1`, read `0x0005` 20 times at ~40 ms intervals. If it is a frame
   counter, it should change (at 30 fps, ~1–2 counts per 40 ms, wrapping at 256).
2. Read it once right before `0x0100=0`, then once after. If it is a running frame counter,
   it freezes after stream-off.
3. Read `0x0002` and `0x0100` to confirm the chip is alive and mode_select actually became 1.

If `0x0005` is static while `0x0100` reads 1, the sensor never actually started its internal
state machine (init/stream problem). If it increments, the sensor is running and the problem is
the MIPI TX/PHY path (see §8).

Also note OPPO's start/stop settings decoded from the vendor library (at file `0x44a0` etc.):

* `start_settings` (`0x44a0`): `0x0100 = 0x0100` with data_type=WORD (16-bit big-endian write:
  first byte `0x01` lands at `0x0100`, second byte `0x00` at `0x0101`) → equivalent to
  `write8(0x0100, 0x01)`.
* `stop_settings` (`0x47d0`): `0x0100 = 0x0000`.
* `groupon_settings` (`0x4b00`): `0x0104 = 0x0001` (8-bit, data_type=BYTE).
* `groupoff_settings` (`0x4e30`): `0x0104 = 0x0000` (8-bit).

So `0x0104` is an 8-bit group-hold register; write `0x0104=0` once after init / before
stream-on to make sure parameter writes are not held. Our driver defines
`S5K2P7_REG_GROUP_HOLD` as `CCI_REG16(0x0104)` but never uses it; if used, it must be
`CCI_REG8(0x0104)`.

---

## 3. The missing OPPO/Exynos Global init

### 3.1 Where it is in the OPPO library

`sensor_lib_t` starts at file offset `0x4008` (`sensor_name` = `"s5k2p7sq"`). Using the
CAF SDK layout, `init_settings_array` starts at file offset `0x9484` and has `size = 2`
(size field `0x00000002` at file `0xad664`). Each `sensor_i2c_reg_setting_array` slot is
`0xbb90` bytes (6000 × 8-byte reg entries + 16 bytes metadata):

| slot | file offset | contents |
| --- | --- | --- |
| init[0] | `0x9484` | `0x6028=0x2000`, `0x0100=0x0000` (delay field 16 = 16 ms) |
| init[1] | `0x15014` | 38 entries: `0x6214=0x7971` ... `0x31fa=0x0001` |

Table metadata for init[0] sits at `0x15004..0x15013` and contains the bytes that can be
misread as `{0x0002, 0x0000, delay=10}`; it is metadata, not a register write. Likewise, the
`{0x0000,0x0000,delay=2}` / `{0x0002,0x0000,delay=0}` patterns at the end of each mode-table
slot are metadata, not writes. The first real write of the OPPO init is `0x6028=0x2000`,
`0x0100=0x0000`, then the Global table.

### 3.2 Exact init sequence to write (from OPPO lib, validated against Exynos Global)

All writes 16-bit address + 16-bit data unless marked 8-bit. `0x602A` = indirect address,
`0x6F12` = indirect data, on page `0x2000`.

```text
W16 0x6028 0x2000
W16 0x0100 0x0000
delay 12–16 ms                     # OPPO slot0 delay=16 ms; Exynos IXC_MODE_DELAY 0x3000 ≈ 12 ms
W16 0x6214 0x7971
W16 0x6218 0x7150
W16 0xf51a 0x0076
W16 0x3256 0x0001
W16 0x3274 0x00e2
W16 0x35aa 0x000f
W16 0x35ce 0x0011
W16 0x3276 0x00b9
W16 0x35ac 0x000f
W16 0x35d0 0x0011
W16 0x6028 0x2000
W16 0x602a 0x1c50 ; W16 0x6f12 0x1600
W16 0x602a 0x3684 ; W16 0x6f12 0xffff ; W16 0x6f12 0xffff
W16 0x602a 0x368c ; W16 0x6f12 0x0000 ; W16 0x6f12 0x0000
W16 0x3092 0x0200
W16 0x3088 0x0101
W16 0x3816 0x0180
W16 0x3818 0x0180
W16 0x37de 0x1304
W16 0x6028 0x2000
W16 0x602a 0x1b30 ; W16 0x6f12 0x0100
W16 0x602a 0x1b32 ; W16 0x6f12 0x0140
W16 0x602a 0x1b34 ; W16 0x6f12 0x0140
W16 0x602a 0x1b36 ; W16 0x6f12 0x64c6
W16 0x602a 0x1b38 ; W16 0x6f12 0x64a6
W16 0x602a 0x1b3a ; W16 0x6f12 0xf442
W16 0x31fa 0x0001
# optional safety: release parameter hold
W8  0x0104 0x00
```

Exynos `sensor_2p7sq_setfile_A_Global[]` (26 MHz) is the same list plus `0x6028=0x2000`,
`0x0100=0x0000`, delay, and `0xf47c=0x0019`; it has the `0x1b30..0x1b3a` block before
`0x3816/0x3818/0x37de`. Order of those independent analog writes should not matter. The
S10 copy (`fimc-is-cis-2p7sq-setA.h`) is byte-for-byte the same.

### 3.3 What our driver currently writes vs. this

Our `s5k2p7_init1_regs`/`s5k2p7_init2_regs` are exactly MTK `addr_data_pair_init1_s5k2p7`
(51 entries) + `addr_data_pair_init2_s5k2p7` (122 entries). They contain:

* MTK TNP firmware writes via `0x602a/0x6f12` at `0x1f94, 0x1ebc, 0x21b0, 0x2250, 0x1b26,
  0x1ae2, 0x1aea, 0x1acc` (plus the real TNP MCU image in `/tmp/s5k2p7_mtk.c`: `uTnpArrayA`
  at `0x3E10`, `uTnpArrayB` at `0x4364`, loaded via `0x6004` burst). OPPO/Exynos never load
  this TNP image, so it is **not required for MIPI**.
* `0x3190=8`, `0x3246=1`, big `0x3588..0x36ea` table, `0x3056=0x100`, `0x0b0e=0`,
  `0x30d4=1`, `0x0b04=0x0101`, `0x0b08=0`, `0x307c=0x0340`, `0x0b00=0x0080`,
  `0x3060=0x0742`, `0x602a/0x6f12` at `0x1e10/0x1e84/0x1c7a/0x1ca2`.
* **None** of OPPO's Global values: `0xf51a, 0x3256, 0x3274, 0x35aa, 0x35ce, 0x3276,
  0x35ac, 0x35d0, 0x3092, 0x3088, 0x3816, 0x3818, 0x37de, 0x31fa` (only `0x6028=0x2000`
  and `0xb138=0` overlap).
* Register writes in the OPPO library that do **not** exist anywhere:
  `0x0b00`, `0x0b08`, `0x3060`, `0x307c` (0 occurrences); `0x0b04` only appears as `0x0000`.
  These MTK-only writes are prime suspects for holding the sensor in a non-output state; at
  minimum they are unnecessary and should be removed in a clean test.

Note the OPPO/Exynos `0x0b0e` handling differs too: OPPO's mode tables write `0x0b0e=0x0000`
(16-bit), Exynos writes `0x0b0e=0x0100` (16-bit; big-endian first byte `0x01` → `0x0b0e=1`),
MTK preview writes `0x0b0e=0` in init2 and then `write8(0x0b0e, 0x01)` at the end of
`preview_setting()`. Our 8-bit `0x0b0e=1` is equivalent to Exynos's `0x0100`.

---

## 4. OPPO 2320x1744 mode table (T2) vs MTK preview

Correct extraction:
* OPPO `libmmcamera_s5k2p7sq.so`, `res_settings_array` starts at file `0xad668` (T0).
  Slots are `0xbb90` apart. The 2320x1744 table is slot index 2:
  **file `0xc4d88`..`0xc4f38`, 55 entries**, first `0x6028=0x2000`, last `0x6214=0x7970`.
  (The `{0x0002,0,0}` at `0xc4d80` and `{0,0,2}` at `0xc4d78` are slot metadata; there is
  no `0x0002` register write. Our existing `mode_2320x1744_regs[]` is already exactly T2.)
* Exynos 2304x1728 (closest binned mode) is `sensor_2p7sq_setfile_A_2304x1728_30fps[]`;
  Exynos 4640x3488 is the full-size reference.

Differences between OPPO T2 and MTK preview (important ones):

| reg | OPPO T2 | MTK preview | comment |
| --- | --- | --- | --- |
| `0x0340` VTS | `0x0e38` (3640) | `0x0e1a` (3610) | OPPO 30 fps, MTK 30.3 fps |
| `0x0346` crop y | `0x0000` | `0x0008` | |
| `0x034a` crop y2 | `0x0d9f` | `0x0da7` | |
| `0x030e` secnd PLL mult | `0x0071` | `0x007c` | → 1356 vs 1488 Mbps/lane |
| `0x0308/0x030a` | not written | `0x0008` / `0x0001` | OPPO leaves defaults; Exynos writes them |
| `0x0900` binning/ratio | `0x0011` | `0x0122` | T2 uses **scaling**, not 2x2 binning |
| `0x0400` scaling mode | `0x0002` | `0x0000` | T2 full scaling |
| `0x0404` down_scale | `0x0020` | `0x0010` | T2 2x downscale |
| `0x300a` | `0x0001` | `0x0000` | **only T2** among OPPO modes sets 1 |
| `0x0b0e` | `0x0000` | written later as 8-bit `1` | see §3 |
| `0x30d4` | `0x0001` | absent | |
| `0x30d8` | `0x0000` | absent | only T2 = 0; all other OPPO modes `0x0100` |
| `0x304c` | `0x0300` | absent | |
| `0x3056` | `0x0100` | absent | |
| `0x31b0` | `0x0008` | absent | |
| `0x31d2` | `0x0100` | absent | |
| `0x37f6` | `0x0011` | absent | binned/scaled marker (full modes = `0x0001`) |
| `0x319a/0x319c` | `0x0000/0x0130` | absent | binned pair (full modes `0x0100/0x0103`) |
| `0x37c0/0x37c2` | `0x0002/0x0103` | uses `0x37b0/0x37b2` | different register pair! |
| `0xf440` | `0x402f` | absent | |
| `0xf47c` | `0x0015` | absent | mode-specific (other modes 0x16/0x19) |
| `0x602a/0x6f12` | `0x1266=0`, `0x1268=0`, `0x1bb0=0x0100` | absent | |
| `0x0200/0x0202/0x0204` | `0x0200/0x0d00/0x0020` | absent | default exposure/gain |
| `0x0136` | `0x1800` | `0x1800` | 24 MHz MCLK |
| `0x0114` | `0x0300` | `0x0300` | 4 lanes RAW10 |
| `0xb138` | `0x0000` | absent | |

Other OPPO modes confirm the pattern (T0/T6/T7 are 4640x3488 full-size: `0x37f6=1`,
`0x319a=0x100`, `0x319c=0x103`, `0x30d8=0x100`, `0xf47c=0x19`; T1/T3/T4/T5 are
binned/cropped: `0x37f6=1`, `0x319a=0`, `0x319c=0x130`, `0x30d8=0x100`, `0xf47c=0x16`).
Only T2 (2320x1744) is `0x300a=1, 0x30d8=0, 0x0400=2, 0x0404=0x20, 0x0900=0x11, 0x37f6=0x11`.

**Actionable implication:** if we stay on the MTK preview table, the most suspicious missing
bits for 2320x1744 are `0x300a=1`, `0x37f6=0x11`, `0x30d4=1`, `0x30d8=0`, `0x304c=0x300`,
`0x3056=0x100`, `0x31b0=8`, `0x31d2=0x100`, `0x37c0=2/0x37c2=0x103`, `0xf440=0x402f`,
`0xf47c=0x15`, `0x602a/0x1bb0/0x6f12=0x100`. But switching to the real OPPO T2 table is
cleaner than patching MTK's table.

PLL/mode numbers (24 MHz MCLK):

| table | `0x0306` | `0x030e` | MIPI DDR | Mbps/lane | `link_freq` |
| --- | --- | --- | --- | --- | --- |
| OPPO T2 | 0x69 | 0x71 | 678 MHz | 1356 | **678000000** |
| OPPO T0/T6/T7 | 0x69 | 0x70 | 672 MHz | 1344 | 672000000 |
| MTK preview | 0x69 | 0x7c | 744 MHz | 1488 | **744000000** |
| Exynos (26 MHz) | 0x60 | 0x73 | 747.5 MHz | 1495 | 747500000 |

Formula: `pclk = 24 MHz * 0x0306 * 4 / (0x0304 * 0x0300)` (OPPO T2 → 560 MHz);
`MIPI bitrate = 2 * ext_clk * 0x030e / 0x030c` (Exynos: 2*26*115/4 = 1495 Mbps ✓).
Our `738000000` is wrong for every table; it should be 678 MHz with T2 or 744 MHz with MTK
preview. (Also `pixel_rate` should be ~560 Mpix/s for T2; current control derives 590.4 M from 738.)

Exynos stream-on (`sensor_2p7sq_cis_stream_on`) for reference:

```c
ret = sensor_2p7sq_cis_group_param_hold_func(subdev, 0x00);  /* write8(0x0104, 0) */
...
cis->ixc_ops->write16(client, 0x6028, 0x4000);
cis->ixc_ops->write8(client, 0x0100, 0x01);
if (is_vender_wdr_mode_on(cis_data))
    cis->ixc_ops->write8(client, 0x0216, 0x01);
else
    cis->ixc_ops->write8(client, 0x0216, 0x00);
```

Note: Exynos does **not** rewrite `0x6214=0x7970` at stream-on; the mode table already ends
with it. OPPO start_settings only writes `0x0100=0x0100`. MTK `streaming_control(enable)`
writes `0x6214=0x7970` then `0x0100=1` (without a page switch; page is `0x2000` from init2).

---

## 5. `0x6028` page semantics (empirically verify)

What the code shows for S5K2P7SQ (Exynos + OPPO):

* **Page `0x2000`** is the normal page for:
  * Global init writes: `0x6214`, `0x6218`, `0xf51a`, `0x3256`, ..., `0x3092`, `0x3088`,
    `0x3816`, `0x3818`, `0x37de`, `0x31fa`;
  * indirect TNP/parameter writes: `0x602a` (address) + `0x6f12` (data);
  * mode-table direct writes: `0xf440`, `0x37f6`, `0x319a`, `0x319c`, `0x0b0e`, `0x30d4`,
    `0x30d8`, `0x3056`, `0x3004`, `0x300a`, `0x0340..`, `0x0300..`, `0x0900`, `0x304c`,
    `0x3098`, `0x30c0`, `0x0114`, `0x0216`, and the final `0x6214=0x7970`.
* **Page `0x4000`** is used for:
  * the OPPO small table A/B: `0x6028=0x4000`, `0x3098=...`, `0x30c0=...`;
  * the final stream-on in Exynos: `0x6028=0x4000`, then `0x0100=1` (Exynos does not write
    `0x6214` again there).

Our driver's `s5k2p7_start_streaming()` currently does:

```c
0x6028 = 0x4000;
0x3098 = 0x0164; 0x30c0 = 0x0300;
/* apply_mode(): mode_mtk_2320x1744_regs (no 0x6028 of its own) */
0x0b0e = 0x01;
...
0x6028 = 0x4000;
0x6214 = 0x7970;
0x0100 = 0x01;
```

So the entire mode table is written on **page `0x4000`** at stream-on. This is wrong for the
MTK table and for OPPO T2 (T2 begins with `0x6028=0x2000` and all its direct writes are on
`0x2000`). At probe time `s5k2p7_configure()` applies the same table after init2, which ends
with `0x6028=0x2000` — so probe's write was on the right page, but stream-on re-applies it on
the wrong page and may corrupt the page-`0x4000` state. This is a concrete, testable bug.

Also `0x6214=0x7970` should be written on page `0x2000` (end of mode table / MTK
`streaming_control`), before switching to `0x4000` for `0x0100=1`. Our driver writes it under
`0x4000`.

**Page probe procedure** (no kernel change needed if the sensor is left powered; use
`/dev/i2c-4` or the driver's i2c access):

```text
# after init, before stream
W16 0x6028 0x2000; R 0x3098,0x30c0,0x300a,0x0b0e,0x3004,0x3056,0x30d4,0x30d8,0x0340,0x6214,0x0104
W16 0x6028 0x4000; R same
```

If a register's value differs between pages, it is banked; if it stays the same, it is global.
This will show whether our earlier mode writes landed on the intended bank and whether
`0x3098/0x30c0` really require page `0x4000`. Note Exynos writes `0x3098/0x30c0` on page
`0x2000` (no page switch) yet the OPPO T5 tail switches to `0x4000` for them; a readback probe
will settle whether page `0x4000` is required or whether both pages alias.

Caveat: upstream S5K3T2 uses the **opposite** convention (`0x4000` for normal direct
registers, `0x2000` for `0x602a/0x6f12`), so `0x6028` page values are definitely per-sensor
and must be verified by readback, not assumed.

---

## 6. Small tables `0x3098/0x30c0`

Extracted from the OPPO lib:

```text
A @ file 0x5e20 (and immediately after T5 at 0xe81f0):
  0x6028 = 0x4000
  0x3098 = 0x0164
  0x30c0 = 0x0300

B @ file 0x6480:
  0x6028 = 0x4000
  0x3098 = 0x0064
  0x30c0 = 0x0000
```

Exynos `is-cis-2p7sq-setA.h` writes `0x3098=0x0164`, `0x30c0=0x0300` inside **every** mode
table (including 2304x1728 binned and 1152x864 HFR). So variant A is the normal setting;
B (`0x0064/0x0000`) is the only other variant in the OPPO lib and is likely a disabled /
dual-cam-slave / alternate-module setting. There is no evidence these are the main MIPI gate;
use A (which our driver already writes) on page `0x4000`, but keep them out of the way of the
mode table page.

The OPPO lib also has `dualcam_settings`/test-pattern slots near file `0x5e20`/`0x6480`; these
values (`0x3098/0x30c0`) look like "dual-camera/PDAF sideband" controls. They are **not** the
same as MTK's TNP firmware.

---

## 7. Candidate gating registers (what is actually required)

From Exynos/OPPO working sequences, the sensor-side output path seems to require:

* **Global init**: `0xf51a=0x76`, `0x3256=1`, `0x3274=0xe2`, `0x35aa=0xf`, `0x35ce=0x11`,
  `0x3276=0xb9`, `0x35ac=0xf`, `0x35d0=0x11`, `0x3092=0x200`, `0x3088=0x101`,
  `0x3816=0x180`, `0x3818=0x180`, `0x37de=0x1304`, `0x31fa=1`, and the indirect
  `0x602a/0x6f12` writes at `0x1c50/0x3684/0x368c/0x1b30..0x1b3a`.
* **Mode**: `0xf440=0x402f`, `0x37f6=0x11` (binned) or `1` (full), `0x319a/0x319c`,
  `0x3056=0x100`, `0x602a=0x1266/0x1268/0x1bb0`, `0x30d4=1`, `0x30d8`, `0xb138=0`,
  `0x31b0`, `0x3004=3`, `0x300a` (T2=1), `0x304c=0x300`, `0x31d2=0x100`, `0x0136=0x1800`,
  PLL `0x0300=3, 0x0302=1, 0x0304=6, 0x0306=0x69, 0x030c=4, 0x030e=0x71` (T2),
  `0x0308=8, 0x030a=1`, `0x0114=0x0300`, `0x3004=3`, `0x0216=0`, and `0x6214=0x7970`.
* **Stream-on**: `0x6028=0x4000`, `0x0100=0x01`, `0x0216=0x00`; `0x0104=0x00` before.
* **Do not need / likely harmful (MTK-only)**: `0x0b00=0x0080`, `0x0b04=0x0101`,
  `0x0b08=0x0000`, `0x3060=0x0742`, `0x307c=0x0340`, MTK TNP firmware, `0x3190..0x36ea`
  big table, `0x30d4=1` in init (it is in mode tables anyway), and `0x0b0e=1` if using the
  OPPO T2 table (T2 sets it to 0; Exynos sets 1 — test both).

`0x0b0e`: OPPO all modes = `0x0000`; Exynos all normal modes = `0x0100` (= `0x0b0e=1` for
an 8-bit register); MTK preview writes 8-bit `1` after the table. It is probably a
PDAF/TNP/internal enable, not the main MIPI enable. Test with 0 and 1; do not assume it is
required. `0x6214` (0x7971 during init → 0x7970 before stream) and `0x0100=1` are the closest
things to a "MIPI/stream enable" in the register set.

---

## 8. Ranked next experiments

### Experiment 1 (do first): clean OPPO Global init + OPPO T2 mode, correct pages, 678 MHz

1. Power/reset as now (reset low → rails + 24 MHz MCLK → release reset → ≥7 ms).
2. Write OPPO/Exynos Global init per §3.2 (`0x6028=0x2000`, `0x0100=0`, delay, then the 38
   entries, then `0x0104=0`).
3. Apply OPPO T2 mode table (55 entries; our existing `mode_2320x1744_regs[]`) on page
   `0x2000` (T2 itself writes `0x6028=0x2000` at entry 1). It ends with `0x6214=0x7970`.
4. Optional: `0x6028=0x4000`, `0x3098=0x0164`, `0x30c0=0x0300` (Exynos has these in all
   modes; OPPO T2 omits them).
5. Stream-on: `0x6028=0x4000`, `0x0100=0x01` (8-bit), `0x0216=0x00`, sleep 5 ms.
6. Set `link_freq = 678000000` (and ideally pixel_rate = 560000000) for T2's PLL (`0x030e=0x71`).
7. Verify: `0x0005` time series; `0x0100` reads 1; read back `0x0340=0x0e38`, `0x0342=0x1400`,
   `0x034c=0x0910`, `0x034e=0x06d0`, `0x030e=0x0071`, `0x300a=1`, `0x30d4=1`, `0x30d8=0`,
   `0x6214=0x7970`. Watch CSIPHY IRQ/CSID status.

Expected order of results: if this works, CSIPHY starts seeing LP/HS transitions and CSID gets
SOF. If `0x0005` now increments but CSIPHY still sees nothing, the remaining issue is on the
CSI/PHY side (link freq, lanes, settle, 3ph vs 3.5 PHY) — see §9.

### Experiment 2: isolate init vs. mode

* 2a: OPPO Global init + **MTK preview** table (with `0x0b0e=1`), but page-correct
  (switch to `0x2000` before the mode table; `0x6214=0x7970` there; `0x6028=0x4000` only
  before `0x0100=1`). Use `link_freq=744000000`.
* 2b: MTK init1/init2 + **OPPO T2** table, page-correct. Use `link_freq=678000000`.
  This tells whether the missing Global init or the mode table is the blocker.

### Experiment 3: strip MTK-only writes / test `0x0b0e`

* Starting from Experiment 1, test toggling `0x0b0e=0` vs `0x0b0e=1` (write 8-bit, page
  `0x2000`), and `0x3098/0x30c0` present vs absent.
* Remove `0x0b00/0x0b04/0x0b08/0x3060/0x307c` and the TNP firmware if testing the MTK init;
  these are absent from both OPPO and Exynos working drivers.
* If using the MTK preview table, add the missing T2-specific writes instead of replacing
  the whole table: `0x300a=1`, `0x37f6=0x11`, `0x30d4=1`, `0x30d8=0`, `0x304c=0x300`,
  `0x3056=0x100`, `0x31b0=8`, `0x31d2=0x100`, `0x37c0=2`, `0x37c2=0x103`,
  `0xf440=0x402f`, `0xf47c=0x15`, `0x602a=0x1266/0x1268/0x1bb0`, `0x0400=2`, `0x0404=0x20`.

### Experiment 4: page readback + `0x0005` proof

* Do the page probe in §5; record results. In particular, check whether our writes to
  `0x300a`, `0x0b0e`, `0x30d4`, `0x30d8`, `0x3056`, `0x3004` are actually visible on page
  `0x2000`/`0x4000` as expected, and read `0x0104` after init (must be 0).
* Read `0x0005` 20× at 40 ms intervals while streaming and after stream-off. Also check
  whether `0x0005` changes when `0x0100` goes 0→1 and whether it resets on power cycle.

### Experiment 5: if sensor is definitely running (0x0005 increments) but PHY sees nothing

* Recheck CSIPHY: the mainline 3ph-1.0 lane config vs. vendor 3.5 (see `docs/research-csiphy.md`);
  `link_freq` must match the table used (678 MHz for OPPO T2; 744 MHz for MTK preview).
* Try the Exynos 2304x1728 table adapted to 24 MHz (PLL 0x0306≈0x68/0x69, 0x030e≈0x7c,
  0x0136=0x1800) or MTK preview with link 744 MHz; if one mode produces lane activity, the
  issue is mode-specific analog settings rather than the Global init.
* Check CSID/ISPIF/VFE path is as fixed in camera.md; testgen works, so focus on CSIPHY lane
  mapping/settle and sensor MIPI TX.

---

## 9. Open questions / limits

* We could not find a public S5K2P7 register map/datasheet; register semantics are inferred
  from the Exynos 2P7SQ driver, OPPO vendor tables, and the MTK reference. In particular
  `0x300a`, `0x30d4`, `0x30d8`, `0x3098`, `0x30c0` names/bitfields are not documented; treat
  the above as empirical.
* The OPPO vendor library's exact `sensor_lib_t` layout differs from the 2019 CAF header
  (older `sensor_id_info_t` with no embedded settings; ~`0xbb90` byte settings slots). We
  located the tables by slot arithmetic and by matching the Exynos setfiles; the init/T2
  content is trustworthy even though not every metadata field is decoded.
* The S5K2P7SQ module in the R11s is a 24 MHz MCLK variant; Exynos setfiles are for 26 MHz.
  Do not copy Exynos PLL values (`0x0306=0x60`, `0x030e=0x73`) without recomputing; OPPO T2's
  values (`0x0306=0x69`, `0x030e=0x71`, `0x0136=0x1800`) are the 24 MHz ones.
* No hardware was touched; all register writes above are proposals for the parent to test.
