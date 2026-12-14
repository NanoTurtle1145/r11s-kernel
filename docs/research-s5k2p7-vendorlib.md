# S5K2P7 vendor sensor-lib reverse engineering (`libmmcamera_s5k2p7sq.so`)

Offline analysis of OPPO 17011 (`r11s-kernel-publish/vendor-camera/s5k2p7/libmmcamera_s5k2p7sq.so`,
plus `libmmcamera_s5k2t7sm.so` and `oppo-17011/lib/libmmcamera_imx398.so` for layout cross-checks).
No phone touched, no kernel source changed.

## 0. TL;DR — what the vendor would write that we do not

1. **The blob is not a pointer-based `sensor_lib_t`.** `sensor_open_lib()` returns
   vaddr **0x5008** (file **0x4008**), and the whole ~1.2 MB `.data` image is a *fixed-layout
   inline struct*: tables are embedded at fixed struct-relative offsets and referenced by
   **hard-coded offsets** in code / HAL, not by pointers. `.data` has **no relocations**
   (the single `R_ARM_RELATIVE` at 0x5000 is `__dso_handle`). The only relocated camera
   pointers are the two `R_ARM_ABS32` slots at vaddr **0x153be4/0x153bec** (file
   0x152be4/0x152bec) = `s5k2p7sq_calculate_exposure` / `s5k2p7sq_fill_exposure_array`.
   A "pointer + size + data_type + addr_type + delay" `msm_camera_i2c_reg_setting` layout
   does **not** exist here.
2. **There is an OPPO-specific init table we never wrote**: 38 records at file **0x15014**
   (vaddr 0x16014, struct+0x1100c). It programs PLL/analog (`0x6214=0x7971`,
   `0x6218=0x7150`, `0xf51a`, `0x3256/0x3274/0x3276/0x35aa/0x35ac/0x35ce/0x35d0`,
   `0x3092`, `0x3088`, `0x3816/0x3818`, `0x37de`, `0x31fa`, plus indirect
   `0x602a/0x6f12` writes). 27 of its 38 writes are **absent** from the MTK init1+init2
   currently in the driver, and 2 more (`0x3276`, `0x35ac`) have different values — 29
   mismatches total (see §3).
3. **The driver is currently using the MTK preview table, not OPPO's.** `supported_modes[]`
   points at `mode_mtk_2320x1744_regs` (37 entries); the OPPO 2320x1744 table
   (`mode_2320x1744_regs`, 55 entries) is compiled but unused. OPPO's table differs in
   timings, crop, 0x0900, 0x038x, 0x040x, 0x030e, 0x300a, 0x37c0 and adds `f440`, `37f6`,
   `319a/319c`, `f47c`, `3056`, the 0x1266/0x1268/0x1bb0 indirect block, `0x0b0e=0`,
   `30d4/30d8`, `b138`, `31b0`, `0200/0202/0204`, `304c`, `31d2`.
4. **Vendor's pre-stream / stream-on sequence differs from ours**:
   * stop/pre-init: `6028=2000; 0100=0000; delay 16 ms` (file **0x9484**; we use
     `6028=4000` and no 16 ms).
   * stream-on value in the vendor blob is **`0x0100 = 0x0100`**, after a 1 ms delay
     (struct+0x490..0x498, file **0x4498/0x44a0**). IMX398's equivalent is
     `0x0100=0x0001`; S5K2T7SM's is `0x0100=0x0103`. So `0x0100=0x0001` is *not* what
     OPPO's own S5K2P7 lib writes (worth testing `0x0100=0x0100`).
   * vendor order is: stop/standby → init(38) → mode(55) → small MIPI table A
     (`6028=4000; 3098=0164; 30c0=0300`) or B (`3098=0064; 30c0=0000`) → stream on.
   * The vendor mode table ends with `0x6214=0x7970` while bank **0x2000** is selected;
     our driver switches to `0x6028=0x4000` *before* writing `0x6214`. That may write the
     wrong page.
5. **CSI/link frequency**: `out_info[]` at file 0x151850 gives `vt_pixel_clk = 560,000,000`
   for every mode (HTS×VTS×fps = 560 MHz). 4-lane RAW10 ⇒ **link_freq ≈ 700 MHz DDR**,
   not 738 MHz. Lane count is in the mode tables: `0x0114=0x0300` (4 lanes) in all 8
   tables. No settle-count field exists in the lib.
6. **`0x0005` is not a register write.** No table in the lib writes reg `0x0005`. The
   value 5 the user noticed is file 0x152fdc = struct+0x14efd4, the 3rd word of a
   20-byte descriptor `[0,2,2,5,0xa00]` (imx398 analogue `[0,2,1,0,0xa00,1]`). See §7.
7. **Power**: there is no GPIO/regulator power sequence in the lib (no 32/48/50/1 GPIO
   numbers anywhere; the DTS is the source). The only power-related value is
   `24,000,000` (MCLK) at struct+0xc4 (file 0x40cc). The 4-word records at +0x48/+0x120
   look like a clock/power descriptor block but could not be proven; see §6.
8. **`0x0b0e`**: every OPPO mode table writes `0x0b0e=0x0000` (entry 14). The lib
   **never writes `0x0b0e=0x0001`** (only 8 occurrences in the file, all 0, all in mode
   tables). `0x0b0e=1` is an MTK-table behaviour, not OPPO's.
9. **`0x300a`**: `1` only in the 2320x1744 table, `0` in the other 7 mode tables. It is
   the one "enable-like" register unique to the 2320x1744 mode.
10. **`0x3098/0x30c0`**: only in table A (`0x164/0x300`), table B (`0x64/0x000`) and
    appended to mode table 5 (3264x2448 24 fps). Both are written after `6028=4000`
    (page 0x4000). IMX398's analogous tables at the same offsets use 0x3004/0x3005/0x4668
    (and 0x5a75..), so these two slots are almost certainly the two MIPI/CSI variants;
    A (`0x30c0=0x0300`) is the 4-lane one to try.

---

## 1. How the blob is addressed (evidence)

`sensor_open_lib` (`0x16d0`, Thumb):

```
16d0: 4801  ldr r0,[pc,#4]   ; literal @0x16d8 = 0x00003932
16d2: 4478  add r0,pc        ; Thumb ADD PC = instr+4 = 0x16d6
16d4: 4770  bx  lr
```

`0x3932 + 0x16d6 = 0x5008`. (Verified the `add r,pc` rule with clang: Thumb `ADD Rd,PC`
uses instr+4 without 4-byte alignment; `LDR literal` uses aligned PC.) The same code in
imx398 lands at 0x6008. The word at 0x5000 is the self-relocated `__dso_handle`;
0x5004 is 0.

Decisive code evidence from `s5k2p7sq_fill_exposure_array` (0xe6c..0x16d0):

```
0xf0a: ldr.w r8,[pc,#0x7b4]  @0x16c0 = 0x000040ee
0xf16: add   r8,pc            ; r8 = 0x40ee + 0xf1a = 0x5008  (struct base)
0xf18: ldrh.w r1,[r8,#0xe18]  ; 0x5e20 -> 0 (group-hold pre count)
0xf1e: addw   r3,r8,#0xafa    ; 0x5b02 -> &val of table at 0x5b00
0xf7c: ldrh.w r7,[r8,#0x1ee]  ; 0x51f6 -> u16 0x0340 (VTS register address)
0x106e: ldrh  r5,[r8,#0x1f0]  ; 0x51f8 -> u16 0x0202 (coarse exposure)
0x14d8: ldrh  r6,[r8,#0x1f4]  ; 0x51fc -> u16 0x0204 (analog gain)
0x1644: movw  r1,#0x1148
0x1648: ldrh.w r7,[r8,r1]     ; 0x6150 -> count2 (0)
0x164e: addw  r7,r8,#0xe2a    ; 0x5e32 -> &val of table at 0x5e30
```

So the *host* code reads fixed offsets from the struct and the struct is a large
fixed-layout blob. Cross-lib check: the same offsets hold the same kinds of fields in
imx398 (`struct` 0x6008) and s5k2t7sm (`struct` 0x5008):
0x1e18, 0x2478, 0x379c, 0x547c, 0x1100c, 0x14d848, 0xa9660 are **identical struct-relative
offsets** in all three libs. That is why there are no pointers.

Table terminators: no entry count is stored in the 16-byte descriptor; records stop at
the first `{0,0,0}`. Evidence: s5k2p7 mode0/1/2/4/6/7 are 55 records while mode5 is 58
records (it appends table A), yet all live at the same +0xbb90 slot pitch; s5k2p7 init
is 38 records and s5k2t7sm init is 503 records at the same slot. Treat tables as
zero-terminated. (The 16-byte prefix is *not* CAF's 20-byte `msm_camera_i2c_reg_setting`;
see §2 note.)

---

## 2. Struct / field map (`s5k2p7`, struct base = vaddr 0x5008 = file 0x4008)

| struct off | file off | vaddr | content (S5K2P7) | confidence / meaning |
|---|---|---|---|---|
| +0x000 | 0x4008 | 0x5008 | `"s5k2p7sq"` (32-byte name) | confirmed |
| +0x020 | 0x4028 | 0x5028 | `0x5a` | I2C 8-bit slave addr (7-bit 0x2d); user's "+0x30" is really +0x20 |
| +0x024 | 0x402c | 0x502c | `1` | I2C freq/speed enum (fast) |
| +0x028 | 0x4030 | 0x5030 | `2` | register address type = word (matches byte stream) |
| +0x02c | 0x4034 | 0x5034 | `0` | data-type-ish (0) |
| +0x030 | 0x4038 | 0x5038 | u16 `0x0000`, u16 **`0x2107`**, u16 `0`, u16 `0x0a24` | chip id at **+0x32** (0x2107); +0x36=0x0a24 (imx398 0x0a27, s5k2t7 0) |
| +0x038 | 0x4040 | 0x5040 | `3` (imx398 8, s5k2t7 0) | unknown config count |
| +0x048.. | 0x4050.. | 0x5050.. | 4×u32 records, see §6 | candidate power/clock block (24 MHz at +0xc4) |
| +0x0c4 | 0x40cc | 0x50cc | **`0x016e3600` = 24,000,000** | MCLK 24 MHz (matches DTS `clock-rates = <24000000 0>`) |
| +0x120.. | 0x4128.. | 0x5128.. | 4×u32 records, see §6 | second part of candidate block (sensor-specific order) |
| +0x1e8 | 0x41f0 | 0x51f0 | u16 0x034c, 0x034e, 0x0342, 0x0340, 0x0202, 0, 0x0204, 0 | register-address constants used by exposure code (+0x1ee=0x0340, +0x1f0=0x0202, +0x1f4=0x0204; 0x034c/0x034e = out W/H; 0x0342 HTS) |
| +0x200 | 0x4208 | 0x5208 | `5` (imx398 10, s5k2t7 4) | unknown count (not mode count: we have 8) |
| +0x256..0x292 | 0x4256.. | 0x5256.. | floats/limits; +0x270=4640, +0x274=3488 (active array); +0x280=0x004003ff, +0x284=0x00400040, +0x288=0x40, +0x290=0x00022b00 | 3A/array config; names unverified |
| +0x490 | 0x4498 | 0x5498 | `{0,0,1}` then `{0x0100=0x0100}` | **stream-on** candidate: delay 1 ms, then 0x0100=0x0100 (see §5) |
| +0x7b8 | 0x47c0 | 0x57c0 | prefix `[0,2,2,0]`, then `{0x0100=0}` at +0x7c8 | **stream-off** small table (reg 0x0100=0) |
| +0xae8 | 0x4af0 | 0x5af0 | prefix `[0,2,2,0]`, then `{0x0104=1}` at +0xaf8 | group-hold ON descriptor (used by exposure code only if count>0) |
| +0xe18 | 0x4e20 | 0x5e20 | u16 count = 0; prefix `[0,2,1,0]`, `{0x0104=0}` at +0xe28 | exposure pre-group-hold count (0) / group-hold OFF descriptor |
| +0x1148 | 0x5150 | 0x6150 | u16 count = 0; prefix `[0,2,1,0]` | exposure post-group-hold count (0) |
| +0x1e18 | **0x5e20** | 0x6e20 | 3 records: **0x6028=0x4000, 0x3098=0x0164, 0x30c0=0x0300** | MIPI/CSI **table A** (4-lane candidate) |
| +0x2478 | **0x6480** | 0x7480 | 3 records: **0x6028=0x4000, 0x3098=0x0064, 0x30c0=0x0000** | MIPI/CSI **table B** |
| +0x379c..+0x47b0 | 0x77a4.. | 0x87a4.. | 6 test-pattern tables, 3 recs each (stride 0x334): `6028=4000, 602a=0600, 6f12 = 0x0000/0001/0002/0003/0004/0x0100` | confirmed (0x77a4 etc.) |
| +0x547c | **0x9484** | 0xa484 | 2 records: **0x6028=0x2000, 0x0100=0x0000 (delay=16 ms)** | OPPO stream-off / pre-init slot (in imx398 this slot is the 1065-record init table) |
| +0x1100c | **0x15014** | 0x16014 | **38-record OPPO init table** (see §3) | confirmed; header at +0x10ffc/0x15004 = `[0,2,2,10]` |
| +0x14d848 | **0x151850** | 0x152850 | **out_info[14]**, 0x58 bytes each; 8 filled (S5K2P7) | mode timing/clock descriptors (§4) |
| +0x14dd18 | 0x151d20 | 0x152d20 | `8, 0, 0x1404, 1, 0x22b00, ...` | unknown (count 8?) |
| +0x14ebb0.. | 0x152bb0.. | 0x153bb0.. | exposure func pointers at **vaddr 0x153be4/0x153bec** (`calc_exposure`, `fill_exposure_array`); also 0x153bd8=8 | confirmed via `.rel.dyn` ABS32 |
| +0xa9650 | **0xad650** | 0xae650 | **res_settings_array**: 14 slots × 0xbb90; records at **0xad668 + i·0xbb90** | confirmed; S5K2P7 fills 8, imx398 fills 12 |
| +0x14efc8 | 0x152fd0 | 0x153fd0 | descriptor `[0,2,2,5,0xa00]` | contains the "0x0005" value; NOT a register write |

**Note on the 16-byte table prefixes.** Most reg tables are preceded by 4 words whose
values look like a descriptor: `[0, 2, data_width, extra]` (e.g. mode `[0,2,2,0]`;
imx398 mode `[0,2,1,0]`; init `[0,2,2,10]`; test patterns `[2,2,0,index]`; stream/group
hold `[0,2,2,0]`). `2` in word1 is consistent with word-addressing; word2 is 2 for
S5K2P7/S5K2T7 (16-bit data) and 1 for IMX398 (8-bit data); word3 is 0 normally, 10 for
init, pattern index for test patterns. There is **no pointer and no count**. I could not
map these 4 words onto a standard CAF struct; do not rely on word0/word3 semantics.

**Corrected offsets vs. the task statement:** slave addr is struct+0x20 (not +0x30), chip
id u16 is struct+0x32 (not +0x48); 0x5000 is `__dso_handle`, not part of the struct.
The 2320x1744 55-record table starts at **0xc4d88**; 0xc4d80 holds the single word
`0x00000002`; the `{0,0,2}` delay record is at 0xc4d78 (table−0x10). Table 0's 55 records
start at **0xad668** (marker `{0,0,2}` at 0xad660). The "0x48 before table" offset in the
task note does not match the file.

---

## 3. The OPPO init table (file 0x15014, 38 records)

Bank state starts as whatever the caller left; after the vendor stream-off table it is
0x2000. Records in order:

```
 0: 6214 = 7971        19: 3092 = 0200
 1: 6218 = 7150        20: 3088 = 0101
 2: f51a = 0076        21: 3816 = 0180
 3: 3256 = 0001        22: 3818 = 0180
 4: 3274 = 00e2        23: 37de = 1304
 5: 35aa = 000f        24: 6028 = 2000   <- bank 0x2000
 6: 35ce = 0011        25: 602a = 1b30
 7: 3276 = 00b9        26: 6f12 = 0100
 8: 35ac = 000f        27: 602a = 1b32
 9: 35d0 = 0011        28: 6f12 = 0140
10: 6028 = 2000        29: 602a = 1b34
11: 602a = 1c50        30: 6f12 = 0140
12: 6f12 = 1600        31: 602a = 1b36
13: 602a = 3684        32: 6f12 = 64c6
14: 6f12 = ffff        33: 602a = 1b38
15: 6f12 = ffff        34: 6f12 = 64a6
16: 602a = 368c        35: 602a = 1b3a
17: 6f12 = 0000        36: 6f12 = f442
18: 6f12 = 0000        37: 31fa = 0001
```

Descriptor at 0x15004: `[0, 2, 2, 10]` — probably word-addr / word-data / 10 ms delay.
The table starts with the same two writes as the MTK init1 (`0x6214=0x7971`,
`0x6218=0x7150`) and then takes a completely different PLL/analog path
(0x0f5xx, 0x32xx, 0x35xx, 0x38xx, indirect 0x602a/0x6f12 blocks).

**Diff vs. the driver's MTK `s5k2p7_init1_regs`(51)+`init2_regs`(122):**

* Vendor writes not present in driver init1+init2:
  `f51a=0076`, `3256=0001`, `3274=00e2`, `35aa=000f`, `35ce=0011`, `3276=00b9`,
  `35ac=000f`, `35d0=0011`, `602a=1c50;6f12=1600`, `602a=3684;6f12=ffff,ffff`,
  `602a=368c;6f12=0000,0000`, `3092=0200`, `3088=0101`, `3816=0180`, `3818=0180`,
  `37de=1304`, `602a=1b30..1b3a` block (`0100,0140,0140,64c6,64a6,f442`), `31fa=0001`.
  (27 absent + 2 value mismatches = 29 of 38 records do not match the driver.)
* Same register, different value: `3276` vendor 0x00b9 vs driver 0x00bc; `35ac` vendor
  0x000f vs driver 0x0049.
* Driver has 130 init writes not in the vendor init, mostly MTK PDAF/calibration tables
  (0x32xx/0x33xx/0x34xx/0x36xx), `f44x` block, `3190/3246/3588...`, and the MTK indirect
  `1f94/1ebc/21b0/2250/1b26/...` writes.

Interpretation: OPPO's init is a compact **PLL/analog bring-up** (0x32xx/0x35xx/0x38xx
+ indirect page-0x2000 calibration), not a replacement for the MTK init1+init2
PDAF/calibration tables. The missing vendor writes should be added (at least before the
mode table) and the ordering tested against the MTK tables.

Related: the vendor mode table ends `0x6214=0x7970` while bank 0x2000 is active; our
driver sets `0x6028=0x4000` immediately before `0x6214=0x7970` and before `0x0100=1`.

---

## 4. Mode tables (`res_settings_array`) and `out_info`

Slot layout: **14 slots × 0xbb90 bytes**, records at struct+0xa9660 = file
**0xad668 + i·0xbb90**. Each slot's 55 records are `{u16 reg, u16 val, u32 delay}`;
records end at first `{0,0,0}`. S5K2P7 fills slots 0..7:

| i | records start (file) | WxH | HTS | VTS | notes |
|---|---|---|---|---|---|
| 0 | 0xad668 | 4640×3488 | 5144 | 3610 | 30 fps |
| 1 | 0xb91f8 | 4640×2616 | 6818 | 2738 | crop; `0216=0000` |
| 2 | **0xc4d88** | **2320×1744** | **5120** | **3640** | `300a=0001`; user's table |
| 3 | 0xd0918 | 4640×2616 | 6818 | 2738 | like 1 but `0216=0100` |
| 4 | 0xdc4a8 | 3264×2448 | 6818 | 2738 | |
| 5 | 0xe8038 | 3264×2448 | 6492 | 3594 | 58 records: appends table A at the end |
| 6 | 0xf3bc8 | 4608×3456 | 5144 | 3610 | |
| 7 | 0xff758 | 4640×3488 | 6432 | 3627 | 24 fps |

All tables end with `0x6214=0x7970`; `0x0114=0x0300` in all; `0x0b0e=0x0000` in all;
`0x300a=1` only in mode 2. Full decode available via the snippet in §8.

`out_info[]` at file 0x151850, 14×0x58, 8 filled:

| i | WxH | HTS | VTS | vt_pixel_clk | op_pixel_clk | flags+0x28 |
|---|---|---|---|---|---|---|
| 0 | 4640×3488 | 5144 | 3610 | 560,000,000 | 537,600,000 | 1 |
| 1 | 4640×2616 | 6818 | 2738 | 560,000,000 | 403,200,000 | 1 |
| 2 | 2320×1744 | 5120 | 3640 | 560,000,000 | 271,200,000 | 1 |
| 3 | 4640×2616 | 6818 | 2738 | 560,000,000 | 403,200,000 | 8 |
| 4 | 3264×2448 | 6818 | 2738 | 560,000,000 | 379,200,000 | 32 |
| 5 | 3264×2448 | 6492 | 3594 | 560,000,000 | 316,800,000 | 32 |
| 6 | 4608×3456 | 5144 | 3610 | 560,000,000 | 537,600,000 | 64 |
| 7 | 4640×3488 | 6432 | 3627 | 560,000,000 | 432,000,000 | 32 |

`vt_pixel_clk` is 560 MHz for **all** modes; `HTS×VTS×30 ≈ 560 MHz` for the 30 fps
modes and `HTS×VTS×24 ≈ 560 MHz` for the 24 fps modes (5 and 7). That is the vendor's
timing ground truth.
Derived link rate (4-lane RAW10): `bitrate/lane = 560e6 × 10 / 4 = 1.4 Gbps`, DDR clock
= **700 MHz**. The driver's `link_freq = 738 MHz` and `vts_def=3610` should be revisited
(2320×1744 vendor VTS is 3640).

---

## 5. Stream on/off and the "small tables"

Vendor sequences found in the blob:

1. **pre-init / stop** (file 0x9484, 2 records):
   `6028=2000`, `0100=0000`, per-record **delay 16 ms**.
   (`0100` is written while bank 0x2000 is selected, unlike our stop which selects 0x4000.)
2. **init** — file 0x15014 (38 records, §3).
3. **mode** — file 0xad668 + i·0xbb90 (55 records, §4); ends `6214=7970`.
4. **MIPI/CSI small table A or B**:
   A: `6028=4000, 3098=0164, 30c0=0300` (file 0x5e20, struct+0x1e18);
   B: `6028=4000, 3098=0064, 30c0=0000` (file 0x6480, struct+0x2478).
   Table A is also appended verbatim to mode table 5. IMX398's same slots hold
   A: `3004=1,3005=1,4668=00dc,5a75=1,5a76=3,5a77=0`; B: `3004=1,3005=0,4668=0,5a75=0`.
   ⇒ these are two sensor-specific MIPI/CSI variants; A is the 4-lane/high-rate one.
5. **stream on** (struct+0x490, file 0x4498): delay **1 ms**, then **`0x0100=0x0100`**
   (16-bit record). IMX398 at the same offset: delay 2 ms, `0x0100=0x0001`;
   S5K2T7SM: delay 1 ms, `0x0100=0x0103`, `0x3024=0`.
   This is the strongest candidate for the missing stream-on write. The current driver
   writes `0x0100=0x0001` (8-bit). Try the vendor value.
6. **group hold**: `0x0104=1` at file 0x4b00 (struct+0xaf8) and `0x0104=0` at file
   0x4e30 (struct+0xe28), bracketed as "on/off" descriptors. The exposure code only
   emits them when counts at +0xe18 / +0x1148 are non-zero; **both counts are 0 in this
   build**, so `fill_exposure_array` never writes 0x0104. (Still, bracketing the mode
   write with 0x0104=1/0 is worth trying — the driver defines the register but never
   uses it.)
7. **test patterns** (only for test-pattern mode): files 0x77a4 (0x6f12=0), 0x7ad8 (1),
   0x7e0c (2), 0x8140 (3), 0x8474 (4), 0x87a8 (0x100); each `6028=4000, 602a=0600,
   6f12=<pattern>`; headers `[2,2,0,index]` (index 1..5 for value 1,2,3,4,0x100!).

Vendor "stop" in stream-off table is `0x0100=0`, not `0x0100=3`; our stop writes
`6028=4000; 0100=0` — change the bank to 0x2000 and add the 16 ms delay.

---

## 6. Power sequence and CSI parameters

**Power.** There is no `power_setting_array` with GPIOs/VREGs in the lib. Searching the
whole image for the board's line numbers (32, 48, 50, 1) and rail names finds nothing.
The board power sequence lives in the DTS (`camera@0`: mclk gpio32 @24 MHz, reset
gpio48, vdig pm660l gpio4, vana tlmm50, vaf tlmm1; rails VIO 1.8 V, VANA 3.3 V,
VDIG 1.35 V). The only power-related datum in the lib is `24,000,000` at struct+0xc4.

The 4×u32 records at struct+0x48..0x110 and +0x120..0x190 do look like a generated
clock/power descriptor block:

```
+0x048: 1,1,4,2   1,2,2,0   1,2,0,0   1,1,5,2   1,2,1,0   1,2,3,0   1,1,6,2
+0x0b8: 1,0,0,24000000
+0x0c8: 1,1,0,2
+0x0d8: 1,0,0,0
+0x108: 1,0,0,0
+0x120: 2,3,0,1   1,6,0,1   2,1,0,1   1,5,0,1   2,0,0,1   1,4,0,1   2,2,0,1
```

imx398 has the same multisets in a different order (e.g. array2:
`1,6;2,3;2,1;2,0;1,5;2,2;1,4`); S5K2T7SM matches S5K2P7 exactly. The 24 MHz entry at
+0xb8..+0xc4 is consistent with a clock descriptor `{type=1, val=0, delay=0, rate=24e6}`
and the arrays with a `{seq_type, seq_val, delay/index, config}` power sequence, but the
enum values are not verifiable offline. **Do not derive the power sequence from the lib**;
the DTS is authoritative. At most, the order of the 7 records could be tried if the
DTS ordering is questioned.

**CSI.** The lib has no separate csi_params. What exists:
* lane count: mode tables `0x0114=0x0300` (all 8) and `0x304c=0x0300`. This is the
  4-lane setting (matches DTS `data-lanes = <0 1 2 3>`); no lane-assign register.
* data rate: `vt_pixel_clk = 560 MHz` → link_freq = **700 MHz** (see §4).
* settle count: not in the lib. It is computed by the CSIPHY driver from link freq /
  timer clock; with 700 MHz the current 269.333 MHz timer gives settle ≈ 17, which is
  what the driver already uses. Re-check settle/timer after changing link_freq to 700 MHz.
* `0x3098`/`0x30c0` (tables A/B) are the only other CSI-ish page-0x4000 writes.

---

## 7. Register semantics (from where they are written)

| reg | where written | inferred meaning |
|---|---|---|
| `0x6028` | everywhere (`0x2000`/`0x4000`) | page/bank select (0x6000 block); mode tables/init use 0x2000, PLL/`0x6214`/`0x3098`/`0x30c0` use 0x4000 |
| `0x602a` | init/mode | indirect address inside selected page |
| `0x6f12` | init/mode/test | indirect data for 0x602a |
| `0x6214` | init `7971`, every mode end `7970`, driver `7970` | PLL control; bit0=1 (`7971`) during init/PLL setup, `7970` for normal operation |
| `0x6218` | init `7150` | PLL/clock companion; same first two writes as MTK init1 |
| `0x0100` | stream-off `0000`, stream-on `0100` (vendor), driver `0001` | mode select / streaming enable |
| `0x0104` | tables A/B only (`...=1`, `...=0`) | grouped parameter hold (on/off); not used by fill_exposure_array (counts 0) |
| `0x0114` | all mode tables `0300` | CSI-2 lane count / lane mode (4 lanes) |
| `0x0300/0302/0304/0306/030c/030e` | mode tables | PLL dividers/multipliers; `0x030e` varies per mode (0x42..0x71) and differs from MTK (`0x7c` for 2320x1744) — likely bit-rate/PLL divider. OPPO 2320x1744: `0300=3, 0302=1, 0304=6, 0306=0x69, 030c=4, 030e=0x71` |
| `0x0340/0342` | mode tables | VTS / HTS (`0x0e38/0x1400` = 3640/5120 for 2320x1744) |
| `0x0344/0346/0348/034a` | mode tables | crop x/y/width/height (x start 8, x end 0x1227 etc.) |
| `0x034c/034e` | mode tables | output width/height (`0x0910/0x06d0` = 2320×1744) |
| `0x0900` | mode tables | binning/readout mode (`0x0011` vendor, MTK `0x0122`) |
| `0x0136` | mode tables `1800` | PLL multiplier / clock |
| `0x0200/0202/0204/0216` | mode tables | exposure/gain defaults (0200=0x0200, 0202=coarse, 0204=analog gain 0x20; 0216 mode flag) |
| `0x0b0e` | every mode table entry 14 = `0000` | MIPI/output control? OPPO writes **0**; MTK preview table ends `0x0b0e=1`. The lib never writes 1. |
| `0x300a` | mode 2 = `0001`, others `0000` | mode-specific enable (2320×1744 only); current OPPO table has it, MTK table has 0 |
| `0x3004/304c/3056/30d4/30d8/31b0/31d2` | mode tables | 0x3000-page config; `3056=0x100`, `304c=0x300`, `31d2=0x100`, `30d4=1`, `30d8=0/0x100` in OPPO table |
| `0x3098/0x30c0` | tables A/B (+ mode 5) | page-0x4000 MIPI/CSI variant: A `0x0164/0x0300`, B `0x0064/0x0000`; A is 4-lane candidate |
| `0x0005` | **never** | no table writes reg 0x0005. The value 5 at file 0x152fdc (struct+0x14efd4) is word 3 of descriptor `[0,2,2,5,0xa00]`; the same "5" also appears as struct+0x200 count. It is not a sensor register. |

(`0x0005` also appears as a value inside the generic 4-word config arrays at +0x80 etc.,
which are data words, not register writes.)

---

## 8. Comparison with `libmmcamera_s5k2t7sm.so` and `libmmcamera_imx398.so`

Same struct base semantics (name at +0, slave addr at +0x20, chip id u16 at +0x32:
S5K2T7SM 0x2147, IMX398 0x0098); same fixed struct offsets for init/mode/out_info.
Key differences:

| item | S5K2P7 | S5K2T7SM | IMX398 |
|---|---|---|---|
| slave addr | 0x5a | 0x20 | 0x34 |
| init slot +0x547c | 2 records (stream-off: 6028=2000,0100=0,d16) | 2 records (same shape) | 1065 records (full IMX398 init) |
| init slot +0x1100c | **38** records | **503** records (starts 6214=7970, 6218=7150, 6028=2000, 602a=3fe4, many 6f12...) | **0** records (header `[0,2,1,0]`) |
| mode tables | 8 × 55 (slot5 58) at 0xad668+i·0xbb90 | 7 × 34 at same offsets | 12 × (81..147) at file 0xae668+i·0xbb90 |
| out_info | 8 modes | 7 modes | 12 modes |
| table A at +0x1e18 | 6028=4000,3098=164,30c0=300 | empty | 3004=1,3005=1,4668=dc,5a75=1,5a76=3,5a77=0 |
| table B at +0x2478 | 6028=4000,3098=64,30c0=0 | empty | 3004=1,3005=0,4668=0,5a75=0 |
| stream-on | 0100=0100 (delay 1) | 0100=0103 (delay 1), 3024=0 | 0100=0001 (delay 2) |
| test patterns | 6 tables, 6028/602a/6f12 | 6 tables, same | 4-ish different (0106..) |

S5K2T7SM's huge 503-record init at +0x1100c is the "full init" pattern; S5K2P7 instead
carries only the 38-record PLL/analog init and puts the rest in its 55-record mode
tables. This is why the 38-record table looked "too short" at first — it is genuinely
the whole OPPO init for S5K2P7.

---

## 9. Recommended next experiments (all offline-prepared, no phone changes here)

1. Replace the mode table used by `supported_modes[]` with the OPPO 2320×1744 table
   (already in the driver as `mode_2320x1744_regs`, currently unused) and set
   `vts_def=3640`, `hts_def=5120`, `link_freq=700000000`.
2. Insert the 38-record OPPO init (file 0x15014) **before** the mode table, keeping the
   MTK init1/init2 only for the PDAF/calibration regs that OPPO's table lacks.
3. Start from vendor order: `6028=2000; 0100=0; delay 16 ms` → OPPO init → OPPO mode →
   table A (`6028=4000; 3098=0164; 30c0=0300`) → `0x0100=0x0100` (16-bit). Try table B
   and `0x0100=0x0001` as controls.
4. Try adding `0x0104=1` before the mode/table writes and `0x0104=0` after.
5. Only if still silent: test 0x0b0e=1 after the OPPO mode table (MTK behaviour; OPPO
   lib itself never sets it), and test the `0x3056/0x304c/0x31d2` ordering from the
   OPPO table vs MTK's.
6. Re-check CSIPHY link freq/settle after switching to 700 MHz.

---

## 10. Reproduction snippets

```bash
F=vendor-camera/s5k2p7/libmmcamera_s5k2p7sq.so
llvm-objdump -d --triple=thumbv7-linux-gnueabi \
  --start-address=0xe6c --stop-address=0x16dc "$F"     # fill_exposure_array + open_lib
readelf -r "$F"                                         # only 0x153be4/0x153bec are camera pointers
```

```python
import struct
b=open('libmmcamera_s5k2p7sq.so','rb').read()
def recs(off,n):
    return [(struct.unpack_from('<I',b,off+8*i)[0]&0xffff,
             struct.unpack_from('<I',b,off+8*i)[0]>>16,
             struct.unpack_from('<I',b,off+8*i+4)[0]) for i in range(n)]
print(recs(0x15014,38))                   # OPPO init
print(recs(0xc4d88,55))                   # OPPO 2320x1744 mode
print(recs(0x9484,2))                     # stream-off
print(recs(0x5e20,3), recs(0x6480,3))     # MIPI tables A/B
```

Beware: `.data` vaddr = file offset + 0x1000; struct base vaddr 0x5008 = file 0x4008.
The 2320x1744 table starts at file 0xc4d88 (not 0xc4d80); the first table starts at
file 0xad668 (not 0xad620).

---

## 11. Open questions / unknowns

* Exact semantics of the 16-byte table descriptors (word0, word3), the 4-word config
  arrays at +0x48/+0x120, and the arrays at +0x14dd18/+0x14ec40 onward (+0x14f48c blocks
  look like lens-shading/PDAF or per-mode tables, not register sequences).
* Whether the HAL's table length is zero-termination or fixed max length (not observable
  in the three exported functions; both are consistent with the data).
* Whether `0x0100=0x0100` is a true 16-bit streaming value or a 16-bit write to an
  8-bit register; test `0x0100=0x0100` vs `0x0001`.
* Whether table A or B is selected for 2320×1744 (A's 0x30c0=0x0300 matches 4 lanes;
  B also appears in the blob, so both may be reachable depending on an external
  "sensor mode" parameter not present in the struct).
* Real meaning of 0x3098/0x30c0 (page 0x4000): likely MIPI/PHY rate/lane configuration;
  no code references them.
* `0x0b0e` and `0x300a` semantics: inferred from table placement, not from a datasheet.
