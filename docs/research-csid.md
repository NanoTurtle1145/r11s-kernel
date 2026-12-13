# SDM660 (OPPO R11s) CSID 5.0 vs mainline `camss-csid-4-7.c` — research report

Date: 2026-12-13 (late evening)
Author: delegated research task (`csid-research`)
Scope: read-only source analysis. **The kernel tree was not modified by this task.** The working
tree `/home/nt/项目/r11s-mainline/src/port-723/R11S-7.2.3-sdm660-Nan5heng` was being edited by
another agent while this report was written (see §7 "tree state"); line numbers cite the pristine
7.2.3 tree as first read, with the concurrent edits called out.

Targets studied:

| Purpose | Path |
| --- | --- |
| mainline camss CSID 4.7 ops | `.../drivers/media/platform/qcom/camss/camss-csid-4-7.c` |
| mainline camss CSID core | `.../drivers/media/platform/qcom/camss/camss-csid.c`, `camss-csid.h` |
| mainline camss platform | `.../drivers/media/platform/qcom/camss/camss.c` |
| mainline camss ISPIF | `.../drivers/media/platform/qcom/camss/camss-ispif.c`, `camss-ispif.h` |
| mainline SDM660 DT | `.../arch/arm64/boot/dts/qcom/sdm630.dtsi` (camss node), `sdm660-oppo-r11s.dts` |
| vendor CSID 5.0 driver | `vendor-camera/xiaomi-sdm660-csid/msm_csid.c` (arter97/android_kernel_xiaomi_sdm660, msm-4.4) |
| vendor CSID 5.0 register header | `vendor-camera/xiaomi-sdm660-csid/include/msm_csid_3_5_hwreg.h` |
| vendor exact-phone driver | `vendor-camera/xiaomi-sdm660-csid/color597-oppo-msm_csid.c` (color597/android_kernel_oppo_sdm660-9, `arch/arm64/boot/dts/17011/…`, the R11s ColorOS 9 kernel) |
| vendor SDM660 camera DT | `vendor-camera/xiaomi-sdm660-csid/sdm660-camera.dtsi`, `oppo-17011-camera.dtsi` |
| vendor ISPIF driver (evidence) | `.../msm-4.4/drivers/media/platform/msm/camera_v2/ispif/msm_ispif.c` (same repos) |

The vendor CSID driver **is** open source; there is however **no `msm_csid_5_0_hwreg.h`**:
`qcom,csid-v5.0` is deliberately mapped onto the **v3.5 register parameter set** (see §2.1).

---

## 0. TL;DR / verdict

1. **The "hardware says 5.0, mainline uses `csid_ops_4_7`" mismatch is *not* a register-layout
   mismatch.** The vendor driver maps `qcom,csid-v5.0` → `csid_v3_5` (identical parameter set as
   MSM8996's `qcom,csid-v3.5`), and every CSID register offset used by mainline's
   `camss-csid-4-7.c` is byte-for-byte the same (table in §3). Mainline's `csid_ops_4_7` *is* the
   correct CSID IP driver for this block.
2. **The only functional difference in the 2-phase (D-PHY) data-path register writes** is
   `CORE_CTRL_1[3:0]`: mainline writes `0x9`, the vendor writes `0xF` (and an older-gen
   reverse-engineered Windows stack writes `0x1000F`, i.e. bit 16 additionally set). The bit
   semantics are **not documented in any open source we have**; this is the only CSID-side
   candidate and it is a hypothesis, not a proven bug (§6.4).
3. **mainline never programs CSID `IRQ_MASK` at all** (it is defined but never written for 4.7/4.1).
   The vendor's production build doesn't either — its mask-enable code
   (`msm_csid_set_debug_reg()`) compiles to an empty function unless `DBG_CSID`/`SHORT_PKT_CAPTURE`
   is set. Therefore the observed *"CSID only ever delivers the reset-ack IRQ, no data IRQs"* is
   **expected and proves nothing** about whether data is flowing (§4).
4. **Root cause found, proven from code: CAMSS_660 never instantiates the ISPIF.**
   The vendor's ISPIF for this exact SoC contains the CSID→VFE **RDI routing** registers
   (`ISPIF_VFE_m_RDI_INTF_n_CID_MASK`, `ISPIF_VFE_m_INTF_INPUT_SEL`, `CSI_RDI_CLK_MUX_SEL`) and the
   vendor routes RDI through the ISPIF. mainline has `ispif_res_660`, all ISPIF 660 clocks/regs in
   the DT, and `camss-ispif.c` explicitly supports `CAMSS_660` — but `camss.c` does not allocate
   `camss->ispif` for `CAMSS_660`, so the ISPIF subdev is never created, the graph is
   `csid → vfe` **direct**, and every ISPIF routing register stays at reset. The VFE RDI input is
   physically fed by the ISPIF, so nothing can reach it. This also explains why the CSID **internal
   test-pattern** test failed: TG data must traverse the same ISPIF.
   → **Patch 1** (§6.1) is one line; the lead already applied exactly this line in the working tree
   at 23:11 while this report was being written — see §7.
5. For the next boot, add the CSID IRQ mask + packet-statistics diagnostics (§6.2) so CSID can
   finally be observed; this turns "CSID silent" into a measurable statement.

---

## 1. Vendor CSID driver for sdm660 — what it actually is

The vendor camera stack lives in `drivers/media/platform/msm/camera_v2/sensor/csid/`. It is a single
`msm_csid.c` shared by all `qcom,csid-v*` variants; per-version register maps are positional struct
initialisers in `include/msm_csid_{2_0,2_2,3_0,3_1,3_2,3_4_1,3_4_2,3_5,3_5_1,3_6_0}_hwreg.h`.

### 2.1 `qcom,csid-v5.0` reuses the v3.5 map (proof)

`vendor-camera/xiaomi-sdm660-csid/msm_csid.c`, probe, lines 1188–1193 (identical hunk present in
the OPPO 17011 driver, file `color597-oppo-msm_csid.c`):

```c
	} else if (of_device_is_compatible(new_csid_dev->pdev->dev.of_node,
		"qcom,csid-v5.0")) {
		new_csid_dev->ctrl_reg->csid_reg = csid_v3_5;
		new_csid_dev->ctrl_reg->csid_lane_assign =
			csid_lane_assign_v3_5;
		new_csid_dev->hw_dts_version = CSID_VERSION_V50;
```

and `msm_csid.c:48` defines `#define CSID_VERSION_V50 0x50000000` — exactly the value mainline's
`csid_hw_version()` prints as `5.0.0` (gen=(v>>28)=5, rev=(v>>16)&0xfff=0, step=0).

The R11s vendor DT confirms the compatible: `oppo-17011-camera.dtsi:138-141` and
`sdm660-camera.dtsi:139-141`:

```
	qcom,csid@ca30000  {
		cell-index = <0>;
		compatible = "qcom,csid-v5.0", "qcom,csid";
		reg = <0xca30000 0x400>;
```

MSM8996 (OnePlus 3, `arch/arm/boot/dts/qcom/msm8996-camera.dtsi` of
CyanogenMod/android_kernel_oneplus_msm8996, lines 89/119/148/177) uses
`compatible = "qcom,csid-v3.5"` — i.e. **the same CSID block**. mainline has used `csid_ops_4_7`
for 8x96 since 2018 (`media: camss: csid: Add support for 8x96`, Todor Tomov, commit
`2a05493b5d54`), and that same ops set was reused for SDM660 by commit `9e5d158189c6`
("media: camss: Add support for SDM630/636/660 camera subsystem", AngeloGioacchino Del Regno,
which states "4x CSID v5.0 … very similar to MSM8998/APQ8098").

### 2.2 The v3.5 parameter set, decoded

`include/msm_csid_3_5_hwreg.h` initialises `struct csid_reg_parms_t` **positionally**
(`msm_csid.h:35-78` declares the member order), so every address is recoverable:

```
	0x0, 0x4, 0x8, 0x10, 0x14, 0x18, 0x1C, 0x20, 0x24,
	0x64, 0x68, 0x6C, 0x70, 0x74, 0x78, 0x7C, 0x80,
	0x88, 0x8C, 0x90, 0x94, 0x98, 0x9C, 0xA0,
	0xA8, 0xAC, 0xB4, 0xB8, 0xBC,
	11, 0x7FFF, 0x4, 17, 0x30050000,
	0xC, 0x84, 0xA4, 0x7f010800, 20, 17, 16,
```

decoded:

| field | addr | field | addr |
| --- | --- | --- | --- |
| `csid_hw_version` | 0x00 | `csid_irq_clear_cmd` | 0x64 |
| `csid_core_ctrl_0` | 0x04 | `csid_irq_mask` | 0x68 |
| `csid_core_ctrl_1` | 0x08 | `csid_irq_status` | 0x6C |
| `csid_rst_cmd` | 0x10 | `csid_captured_*` hdr/short | 0x70–0x80 |
| `csid_cid_lut_vc_0..3` | 0x14,0x18,0x1C,0x20 | `csid_pif_misr_dl0..3` | 0x88–0x94 |
| `csid_cid_n_cfg` | 0x24 | `csid_stats_total_pkts/ecc/crc` | 0x98,0x9C,0xA0 |
| `csid_tg_ctrl` | 0xA8 | `csid_tg_dt_n_cfg_2` | 0xBC |
| `csid_tg_vc_cfg` | 0xAC | `csid_3p_ctrl_0` (C-PHY) | 0x0C |
| `csid_tg_dt_n_cfg_0/1` | 0xB4,0xB8 | `csid_version` | 0x30050000 |

plus scalars: `rst_done_irq_bitshift = 11`, `rst_stb_all = 0x7FFF`,
`dl_input_sel_shift = 4`, `phy_sel_shift = 17`, `irq_mask_val = 0x7f010800`,
`err_lane_overflow_offset_2p = 20`, `3p = 17`, `phy_sel_shift_3p = 16`.

### 2.3 Vendor CSID configuration sequence (actual writes)

`msm_csid_config()`, `msm_csid.c:282-436` — 2-phase (D-PHY) path, lines 362–403:

```c
		val = csid_params->lane_cnt - 1;

		for (i = 0, j = 0; i < PHY_LANE_MAX; i++) {
			if (i == PHY_LANE_CLK)
				continue;
			lane_num = (csid_params->lane_assign >> j) & 0xF;
			...
			lane_assign |=
				csid_dev->ctrl_reg->csid_lane_assign[lane_num]
				<< j;
			j += 4;
		}

		val |= lane_assign <<
			csid_dev->ctrl_reg->csid_reg.csid_dl_input_sel_shift;   /* << 4 */
		...
			msm_camera_io_w(val, csidbase +
			csid_dev->ctrl_reg->csid_reg.csid_core_ctrl_0_addr);
			val = csid_params->phy_sel <<
			    csid_dev->ctrl_reg->csid_reg.csid_phy_sel_shift;  /* << 17 */
			val |= 0xF;                                              /* <-- 0xF */
			msm_camera_io_w(val, csidbase +
			csid_dev->ctrl_reg->csid_reg.csid_core_ctrl_1_addr);
```

with `csid_lane_assign_v3_5[PHY_LANE_MAX] = {0, 4, 1, 2, 3}` (`msm_csid_3_5_hwreg.h:18`) and
`enum csiphy_lane_assign { PHY_LANE_D0=0, PHY_LANE_CLK=1, PHY_LANE_D1=2, PHY_LANE_D2=3,
PHY_LANE_D3=4 }` (`msm_csid.h:26-33`).

CID LUT + per-CID cfg, `msm_csid.c:110-124`:

```c
		val = msm_camera_io_r(csid_dev->base +
			...csid_cid_lut_vc_0_addr +
			(csid_lut_params->vc_cfg[i]->cid >> 2) * 4)
			& ~(0xFF << ((cid % 4) * 8));
		val |= (dt << ((cid % 4) * 8));
		...write back same reg...

		val = (csid_lut_params->vc_cfg[i]->decode_format << 4) | 0x3;  /* ISPIF_EN|RDI_EN */
		msm_camera_io_w(val, ... csid_cid_n_cfg_addr + (cid * 4));
```

reset `msm_csid_reset()`, `msm_csid.c:227-260`:

```c
	msm_camera_io_w(csid_dev->ctrl_reg->csid_reg.csid_rst_stb_all,   /* 0x7FFF */
		... csid_rst_cmd_addr);
	rc = wait_for_completion_timeout(&csid_dev->reset_complete, CSID_TIMEOUT);
```

IRQ handler `msm_csid.c:473-502` (production build): reads `csid_irq_status`, completes reset on
bit 11, writes the read value back to `csid_irq_clear_cmd`. Nothing else.

IRQ mask: `msm_csid_set_debug_reg()` (`msm_csid.c:130-158` for `DBG_CSID`, :160-189 for
`SHORT_PKT_CAPTURE`, and an **empty fallback at :190-193** used by production builds). The debug
build writes:

```c
			val = ((1 << csid_params->lane_cnt) - 1) << 20;   /* lane overflow IRQs */
			msm_camera_io_w(0x7f010800 | val, ...csid_irq_mask_addr);
			msm_camera_io_w(0x7f010800 | val, ...csid_irq_clear_cmd_addr);
```

So **the vendor does not enable CSID data interrupts in production either**; only the debug/freeze
paths do (`msm_csid_set_sof_freeze_debug_reg()`, called from `MSM_SD_NOTIFY_FREEZE`, writes the
same `0x7f010800 | lane-overflow` mask, `msm_csid.c:195-225`).

---

## 3. mainline `csid_ops_4_7` vs vendor v5.0 — register-by-register

mainline `camss-csid-4-7.c:19-44` defines:

| mainline symbol | value | vendor v5.0 equivalent | match |
| --- | --- | --- | --- |
| `CAMSS_CSID_CORE_CTRL_0` | 0x004 | 0x04 | ✅ |
| `CAMSS_CSID_CORE_CTRL_1` | 0x008 | 0x08 | ✅ |
| `CAMSS_CSID_RST_CMD` | 0x010 | 0x10 | ✅ |
| `CAMSS_CSID_CID_LUT_VC_n(n)` | 0x014+4n | 0x14,0x18,0x1C,0x20 | ✅ |
| `CAMSS_CSID_CID_n_CFG(n)` | 0x024+4n | 0x24 (+4·cid in driver) | ✅ |
| `CAMSS_CSID_IRQ_CLEAR_CMD` | 0x064 | 0x64 | ✅ |
| `CAMSS_CSID_IRQ_MASK` | 0x068 | 0x68 | ✅ |
| `CAMSS_CSID_IRQ_STATUS` | 0x06c | 0x6C | ✅ |
| `CAMSS_CSID_TG_CTRL` | 0x0a8 | 0xA8 | ✅ |
| `CAMSS_CSID_TG_VC_CFG` | 0x0ac | 0xAC | ✅ |
| `CAMSS_CSID_TG_DT_n_CGG_0/1/2` | 0xb4/0xb8/0xbc | 0xB4/0xB8/0xBC | ✅ |
| `CAMSS_CSID_TG_CTRL_ENABLE/DISABLE` | 0xa06437 / 0xa06436 | `msm_csid.c:432` `0x00A06437` | ✅ |

Data path writes, `camss-csid-4-7.c:89-131`:

```c
			val = phy->lane_cnt - 1;
			val |= phy->lane_assign << 4;
			writel_relaxed(val, csid->base + CAMSS_CSID_CORE_CTRL_0);

			val = phy->csiphy_id << 17;
			val |= 0x9;                              /* <-- vendor writes 0xF */
			writel_relaxed(val, csid->base + CAMSS_CSID_CORE_CTRL_1);
		...
		dt_shift = (cid % 4) * 8;   /* cid = vc*4 = 0 */
		val = readl_relaxed(... CID_LUT_VC_n(0));
		val &= ~(0xff << dt_shift); val |= format->data_type << dt_shift;
		writel_relaxed(val, ... CID_LUT_VC_n(0));

		val = CAMSS_CSID_CID_n_CFG_ISPIF_EN;                 /* BIT(0) */
		val |= CAMSS_CSID_CID_n_CFG_RDI_EN;                  /* BIT(1) */
		val |= format->decode_format << 4;
		val |= CAMSS_CSID_CID_n_CFG_RDI_MODE_RAW_DUMP;       /* 0 */
		writel_relaxed(val, csid->base + CAMSS_CSID_CID_n_CFG(0));
```

* Lane count / lane-assign field: identical (`(lane_cnt-1) | lane_assign<<4`) ✅
* `CID_LUT_VC_0` byte 0 = data type ✅ (`MIPI_CSI2_DT_RAW10` = 0x2b for RAW10)
* `CID_0_CFG` = 0x23 for RAW10 (`decode_format 2 << 4 | 0x3`) — vendor computes exactly
  `(decode_format<<4)|0x3` ✅. The task's "RDI output enable bits" are `CID_n_CFG` bit 1, and
  mainline does set it ✅.
* `CORE_CTRL_1[3:0]`: **0x9 vs 0xF** ⚠️ (only functional delta in this path)
* `IRQ_MASK`: mainline defines 0x068 and **never writes it** (verified by grep over all
  `camss-csid*.c`: only `camss-csid-340/680/gen2/gen3` write masks; `camss-csid-4-7.c` and
  `camss-csid-4-1.c` do not) ⚠️
* reset: `writel(0x7fff, RST_CMD)` + wait for status bit 11, `camss-csid-4-7.c:182-198` — same as
  vendor ✅

### 3.1 lane_assign equivalence (proven equal for this board)

mainline computes (`camss-csid.c:1226-1238`):

```c
	for (i = 0; i < num_lanes; i++) {
		pos = lane_cfg ? lane_cfg->data[i].pos : i;
		lane_assign |= pos << (i * LANE_CFG_BITWIDTH);
	}
```

For a 4-lane set-up with DT `data-lanes = <0 1 2 3>` (as in `sdm660-oppo-r11s.dts:218,750,1260`),
`lane_assign = 0x3210`.

Vendor: userspace sends the PHY positions `0x4320` (D0,D1,D2,D3 = PHY 0,2,3,4) and the driver maps
each nibble through `csid_lane_assign_v3_5[] = {0,4,1,2,3}` (0→0, 2→1, 3→2, 4→3) →
`0x3210`. **equal** ✅. (This is the mapping userspace applies before handing `lane_assign` to the
vendor driver; the vendor DT/daemon uses PHY numbering, mainline uses 0-based data-lane numbering.)

### 3.2 VC/CID mapping (correct for the current RDI0 link, limited in general)

`camss-csid-4-7.c:56-57`: `u8 vc = 0; u8 cid = vc * 4;` → always programs `CID_LUT_VC_0` byte 0 and
`CID_0_CFG` (0x24), i.e. the CSID's **RDI0** output, CID 0. The current topology
(`msm_csid0:1 → msm_vfe0_rdi0:0`, VFE line 0 = `VFE_LINE_RDI0`, `vfe_res_660.line_num = 3`,
`camss.c:1031-1037`) matches that. ✅ for RDI0; mainline's gen-1 CSID cannot be used for RDI1/RDI2
without a per-port loop (same class of bug that the 2026 upstream series
"[PATCH v3 0/5] media: qcom: camss: Fix RDI streaming for various CSIDs" fixed for CSID 680/340/
gen2/gen3 — that series does not touch gen1 4.7/4.1; see patchwork IDs 140287-140299 and
https://patchwork.linuxtv.org/api/patches/?q=RDI%20streaming ).

---

## 4. Does mainline ever enable a CSID interrupt? (task question)

* `camss-csid.c:680-749` `csid_set_power()`: `enable_irq(csid->irq)` — this only **unmasks the GIC
  line**; it does not program the CSID's own `IRQ_MASK` register. `csid_reset()` then relies on the
  reset-done bit (11) arriving, which works because the hardware reset mask default lets bit 11
  through (observed: `csid0 isr status=0x00000800`).
* `camss-csid-4-7.c:160-174` `csid_isr()`: reads `IRQ_STATUS`, writes it to `IRQ_CLEAR_CMD`,
  completes reset on bit 11. Nothing else.
* Net effect: **all CSID data/error interrupts stay masked for the whole run.** With
  `IRQ_MASK` untouched, a CSID that is happily forwarding data and a CSID that receives no packets
  look identical from the driver. The vendor's production driver is in the same situation
  (§2.3). ⇒ the "no CSID data IRQ" observation in `docs/camera.md` cannot be used as evidence.
  This is why the patch in §6.2 adds the mask.

---

## 5. The real missing piece: CAMSS_660 never instantiates the ISPIF

This is independent of the CSID opcode question and is proven from code:

### 5.1 Upstream code path

1. `camss.c:5616-5625` (`sdm660_resources`):
   ```c
   static const struct camss_resources sdm660_resources = {
       .version = CAMSS_660,
       .csiphy_res = csiphy_res_660,
       .csid_res = csid_res_660,
       .ispif_res = &ispif_res_660,          /* <-- ISPIF resource is declared */
       .vfe_res = vfe_res_660,
   ```
2. `camss.c:999-1010` defines `ispif_res_660` with reg names `"ispif", "csi_clk_mux"`, IRQ
   `"ispif"`, and 15 clocks `top_ahb, ahb, ispif_ahb, csi0, csi0_pix, csi0_rdi, …, csi3_rdi`,
   reset clocks `vfe0, csi_vfe0, vfe1, csi_vfe1`.
3. `camss-ispif.c:1113-1120` explicitly supports 660:
   ```c
   else if (camss->res->version == CAMSS_8x96 ||
            camss->res->version == CAMSS_8x53 ||
            camss->res->version == CAMSS_660)
           ispif->line_num = 4;
   ```
   plus `ispif_formats_8x96`, `ispif_isr_8x96`, `ispif_config_pack` for CAMSS_660
   (`camss-ispif.c:832-837, 851-856, 1138-1144, 1172-1176`).
4. **But** `camss.c:5394-5401` (pristine 7.2.3) only allocates the ISPIF object for
   8x16/8x39/8x53/8x96:
   ```c
   if (camss->res->version == CAMSS_8x16 ||
       camss->res->version == CAMSS_8x39 ||
       camss->res->version == CAMSS_8x53 ||
       camss->res->version == CAMSS_8x96) {
           camss->ispif = devm_kcalloc(...);
   ```
   `msm_ispif_subdev_init()` starts with `if (!camss->ispif) return 0;`
   (`camss-ispif.c:1107-1108`) — so for CAMSS_660 the ISPIF is silently skipped, and
   `camss_link_entities()` takes the `else` branch (`camss.c:4966-5027`) and wires
   **CSID → VFE directly**:
   ```c
   } else {
           for (i = 0; i < camss->res->csid_num; i++)
               for (k = 0; k < camss->res->vfe_num; k++)
                   for (j = 0; j < camss->vfe[k].res->line_num; j++) {
                       ... media_create_pad_link(csid entity,
                                                 MSM_CSID_PAD_FIRST_SRC + j,
                                                 vfe entity, MSM_VFE_PAD_SINK, 0);
   ```
   That is exactly the graph observed on the phone (`csiphy0 → csid0 → vfe0_rdi0`, no
   `msm_ispif` entity).
5. The upstream SDM660 DT is written **for** an ISPIF: `sdm630.dtsi` camss node (tree line 2070ff)
   provides reg `ispif` = `<0x0ca31000 0x500>`, reg `csi_clk_mux` = `<0x0ca00020 0x10>`,
   interrupt `ispif` = GIC_SPI 309, and every clock name used by `ispif_res_660`
   (`top_ahb, ahb, ispif_ahb, csi0..3, csi0..3_pix, csi0..3_rdi, vfe0, csi_vfe0, vfe1,
   csi_vfe1`). So the missing allocation is an oversight, and enabling it needs **no DT change**.

### 5.2 Hardware side: RDI really goes through the ISPIF on this SoC

Vendor ISPIF driver (`camera_v2/ispif/msm_ispif.c`) implements the CSID→VFE **RDI** routing
registers, e.g.:

```
ISPIF_VFE_m_RDI_INTF_n_CID_MASK(i, 0)   (lines 636-640)
case RDI0: intf_addr = ISPIF_VFE_m_RDI_INTF_n_CID_MASK(vfe_intf, 0);  (742-752)
case RDI0: ... ISPIF_VFE_m_RDI_INTF_n_STATUS(vfe_intf, 0)             (786-800)
```

and the vendor SDM660 DT has the ISPIF node (`oppo-17011-camera.dtsi:419-422`,
`sdm660-camera.dtsi:421-428`):

```
	qcom,ispif@ca31000 {
		cell-index = <0>;
		compatible = "qcom,ispif-v3.0", "qcom,ispif";
		reg = <0xca31000 0xc00>, <0xca00020 0x4>;
		reg-names = "ispif", "csi_clk_mux";
		interrupts = <0 309 0>;
```

mainline's ISPIF driver contains the same routing logic and will program it once the subdev is
instantiated:

* `ispif_select_clk_mux()` RDI0: `CSI_RDI_CLK_MUX_SEL` (0x008), field `csid << (vfe*12)`
  (`camss-ispif.c:422-470`)
* `ispif_select_csid()` RDI0: `ISPIF_VFE_m_INTF_INPUT_SEL(vfe)` bits 5:4 = csid
  (`camss-ispif.c:572-615`)
* `ispif_select_cid()` RDI0: `ISPIF_VFE_m_RDI_INTF_n_CID_MASK(vfe,0)` = 0x264+0x200·vfe,
  `|= 1 << cid` (`camss-ispif.c:617-656`; cid is hard-coded 0 in `ispif_set_stream()`,
  `camss-ispif.c:802-830`, matching CSID's `cid = 0`)
* `ispif_config_irq()` RDI0 (`camss-ispif.c:658-...`)
* interface selection: `ispif_get_intf(VFE_LINE_RDI0) → RDI0` (`camss-ispif.c:1247-1260`);
  `line->interface` is fixed by the VFE line the ISPIF src pad is linked to
  (`ispif_link_setup`, `camss-ispif.c:1307+`), and `line->csid_id` by the CSID entity linked to
  its sink pad.

⇒ With no ISPIF subdev: `INTF_INPUT_SEL` keeps its reset value (no CSID selected),
`RDI_INTF_0_CID_MASK = 0` (no CID routed), `CSI_RDI_CLK_MUX_SEL` unset (no RDI clock mux).
The VFE's RDI input therefore receives nothing, no matter how perfectly CSID is programmed.

### 5.3 Symptom match

* VFE sees only its own self-contained interrupts (`RESET_ACK` = status0 BIT31,
  `BUS_BDG_HALT_ACK` = status1 BIT8) — no `RDIn_SOF` (status1 BIT(29+n)), no
  `RDIn_REG_UPDATE` (status0 BIT(n+5)): consistent with an empty RDI input.
* CSID's internal test pattern also fails: TPG data is injected into the CSID decoder, but its RDI
  output still has to traverse the unconfigured ISPIF. ⇒ same failure. (This is a very strong
  discriminator: with a missing ISPIF, TPG *must* fail even if the entire CSID and VFE code were
  perfect.)
* CSID delivers only the reset-ack IRQ: expected, its data IRQs are masked (§4).

---

## 6. Patches

The code blocks in this section are snippet-form: hunk headers are abbreviated and context lines
may be trimmed, but every added/removed line is literal. Patch 1 is a one-line change; Patch 2/3
are additions to `camss-csid-4-7.c` that can be applied by hand.

### 6.1 Patch 1 (required): instantiate the ISPIF for CAMSS_660

`drivers/media/platform/qcom/camss/camss.c`, in the CAMSS device allocation (pristine tree line
5394; the working tree already contains this exact change as of 23:11):

```diff
--- a/drivers/media/platform/qcom/camss/camss.c
+++ b/drivers/media/platform/qcom/camss/camss.c
@@ -5394,7 +5394,8 @@ static int camss_probe(struct platform_device *pdev)
 	if (camss->res->version == CAMSS_8x16 ||
 	    camss->res->version == CAMSS_8x39 ||
 	    camss->res->version == CAMSS_8x53 ||
-	    camss->res->version == CAMSS_8x96) {
+	    camss->res->version == CAMSS_8x96 ||
+	    camss->res->version == CAMSS_660) {
 		camss->ispif = devm_kcalloc(dev, 1, sizeof(*camss->ispif), GFP_KERNEL);
 		if (!camss->ispif)
 			return -ENOMEM;
 	}
```

No DT change is required: the R11s DT inherits the SDM660 camss node with `ispif` reg,
`csi_clk_mux` reg, `ispif` IRQ and all ISPIF clocks (`sdm630.dtsi`).

After this change the media graph becomes `csiphy0 → csid0 → msm_ispifN → vfe0_rdi0` (you will see
`msm_ispif0..3` entities). The old `csid → vfe` link no longer exists, so the links must be rebuilt:

```sh
media-ctl -d /dev/media0 -l '"msm_csiphy0":1->"msm_csid0":0[1]'
media-ctl -d /dev/media0 -l '"msm_csid0":1->"msm_ispif0":0[1]'
media-ctl -d /dev/media0 -l '"msm_ispif0":1->"msm_vfe0_rdi0":0[1]'
# the ISPIF interface is chosen by the connected VFE line (RDI0 here) and the CSID id by the
# connected CSID, so any of msm_ispif0..3 can be used for the single RDI0 stream.
```

Check for probe errors first: `dmesg | grep -i 'ispif\|camss'` must **not** contain
`Failed to init ispif sub-device`. If `devm_clk_get("…")` fails, one of the clock names used by
`ispif_res_660` is missing from the camss node (all 15 are present upstream in `sdm630.dtsi`; verify
the board DTS did not shrink the camss node).

Expected new evidence after this patch (this is the decisive test):
* `media-ctl -p` shows the ISPIF entities; `/proc/interrupts` gets an `ispif` line whose count
  increments while streaming;
* VFE status0 gains `RDIn_REG_UPDATE` (BIT 5 for RDI0) and status1 gains `RDIn_SOF` (BIT 29);
* VFE stops reporting `sof timeout`/`reg update timeout`;
* CSID still shows only its reset IRQ unless §6.2 is applied.

### 6.2 Patch 2 (diagnostics, CSID side): enable CSID IRQs + dump packet statistics

This is the part of the task that concerns CSID observability. It mirrors the vendor debug path
(`msm_csid.c:130-158`): mask `0x7f010800` (reset + captured-packet/error bits) plus the per-lane
overflow bits at bit 20 (2-phase), and reports the CSID's own packet counters (`0x98` total rx,
`0x9C` ECC, `0xA0` CRC) plus `IRQ_STATUS`. Add to `camss-csid-4-7.c`:

```diff
--- a/drivers/media/platform/qcom/camss/camss-csid-4-7.c
+++ b/drivers/media/platform/qcom/camss/camss-csid-4-7.c
@@
 #define CAMSS_CSID_TG_DT_n_CGG_2(n)	(0x0bc + 0xc * (n))
+
+/*
+ * CSID v5.0 (SDM660) / v3.5 (MSM8996) debug/observability registers. Same map as
+ * vendor camera_v2's csid_v3_5 (msm_csid_3_5_hwreg.h): stats at 0x98/0x9c/0xa0,
+ * vendor debug mask value 0x7f010800, lane-overflow bits at 20 for 2-phase.
+ */
+#define CAMSS_CSID_STATS_TOTAL_PKTS	0x098
+#define CAMSS_CSID_STATS_ECC		0x09c
+#define CAMSS_CSID_STATS_CRC		0x0a0
+#define CAMSS_CSID_IRQ_RST_DONE		BIT(11)		/* csid_rst_done_irq_bitshift */
+#define CAMSS_CSID_IRQ_DEBUG_MASK	0x7f010800	/* vendor csid_irq_mask_val */
+#define CAMSS_CSID_IRQ_LANE_OVF_SHIFT	20		/* err_lane_overflow_offset_2p */
+
+static void csid_enable_data_irqs(struct csid_device *csid)
+{
+	u32 val = CAMSS_CSID_IRQ_DEBUG_MASK;
+
+	if (csid->phy.lane_cnt)
+		val |= ((1 << csid->phy.lane_cnt) - 1) << CAMSS_CSID_IRQ_LANE_OVF_SHIFT;
+
+	/* clear before unmasking, like the vendor's set_debug_reg()/freeze path */
+	writel_relaxed(val, csid->base + CAMSS_CSID_IRQ_CLEAR_CMD);
+	writel_relaxed(val, csid->base + CAMSS_CSID_IRQ_MASK);
+}
+
+static void csid_dump_stats(struct csid_device *csid, u32 status)
+{
+	/* ratelimited: bits 24..30 of 0x7f010800 may be per-packet events */
+	dev_info_ratelimited(csid->camss->dev,
+		 "csid%u irq status=0x%08x pkts=%u ecc=%u crc=%u\n",
+		 csid->id, status,
+		 readl_relaxed(csid->base + CAMSS_CSID_STATS_TOTAL_PKTS),
+		 readl_relaxed(csid->base + CAMSS_CSID_STATS_ECC),
+		 readl_relaxed(csid->base + CAMSS_CSID_STATS_CRC));
+}
@@ static irqreturn_t csid_isr(int irq, void *dev)
 	value = readl_relaxed(csid->base + CAMSS_CSID_IRQ_STATUS);
 	writel_relaxed(value, csid->base + CAMSS_CSID_IRQ_CLEAR_CMD);
 
+	csid_dump_stats(csid, value);
+
 	if ((value >> 11) & 0x1)
 		complete(&csid->reset_complete);
@@ static void csid_configure_stream(struct csid_device *csid, u8 enable)
 		writel_relaxed(val, csid->base + CAMSS_CSID_CID_n_CFG(cid));
+
+		/* observability only; keeps reset-done (bit 11) enabled */
+		csid_enable_data_irqs(csid);
```

Notes / caveats:
* `0x7f010800` includes bit 11 (`0x800`) so reset completion keeps working; the ISR already clears
  everything it reads.
* Register 0x98..0xA0 is inside the DT-mapped window `<0x0ca30000 0x100>`, 0xa8 (TG) too; no DT
  change.
* If the counters stay 0 while streaming, CSID is *not receiving packets from the PHY* (then the
  problem is CSIPHY/sensor, not CSID/RDI). If they increment but VFE still gets no SOF, CSID is
  decoding and the RDI-output/VFE-input side (i.e. the ISPIF) is at fault.
* The exact meaning of bits 24–30 in `0x7f010800` is not documented in open source; the value is
  simply the vendor's. The mask is for diagnosis, not required for capture. If the log floods,
  drop bits 24–30 and keep only `0x800 | (lane-overflow)`, or print the counters once after the
  first `RDIn`-style event. Note the vendor wraps the same risk with `pr_err_ratelimited`.

### 6.3 Patch 3 (optional, unproven): `CORE_CTRL_1` low nibble 0x9 → 0xF

```diff
--- a/drivers/media/platform/qcom/camss/camss-csid-4-7.c
+++ b/drivers/media/platform/qcom/camss/camss-csid-4-7.c
@@ -100,8 +100,14 @@
-			val = phy->csiphy_id << 17;
-			val |= 0x9;
+			/*
+			 * bits[18:17] = CSIPHY select; bits[3:0] are undocumented
+			 * in mainline. The vendor v3.5/v5.0 driver always writes 0xf
+			 * here (msm_csid.c: val = phy_sel << 17; val |= 0xF;), while
+			 * mainline carries the magic 0x9 from the 2017 8x16 driver.
+			 * If [3:0] gate the four data-lane inputs, 0x9 breaks any
+			 * configuration that needs DL1/DL2.
+			 */
+			val = phy->csiphy_id << 17;
+			val |= 0xf;
 			writel_relaxed(val, csid->base + CAMSS_CSID_CORE_CTRL_1);
```

**Status: hypothesis.** Counter-evidence to keep in mind: mainline has written 0x9 since the
original 8916 driver (commit `0c277ec68561`, 2017) and reuses it for 8x96, so either 0x9 is
sufficient on the older IP or mainline's 8996 capture was never really exercised. The Lumia950XL
reverse-engineering project (`ET-dev-ops/Lumia950XL-Camera`,
`drivers/camera/source/sensor/csi.c:38`) documents a *Windows Phone* stack for MSM8994 writing
`(phy << 17) | 0x1000F` — same `0xF` low nibble, **bit 16 additionally set**. If 0xF alone does not
change behaviour, try `0x1000f | (phy << 17)` (bit 16) as a second experiment. Do not apply this
before Patch 1, because with the ISPIF disabled no CSID-side change can produce frames.

### 6.4 What **not** to change (things already correct)

* CSID register base offsets and the choice of `csid_ops_4_7` for CAMSS_660 (§3).
* `CID_n_CFG` bit 0 (ISPIF_EN) / bit 1 (RDI_EN) / RDI raw-dump mode / decode format 2 for RAW10 —
  identical to vendor (§3).
* `CID_LUT_VC_0` data type programming (§3).
* CSID reset sequence (`RST_CMD = 0x7fff`, wait for status bit 11) (§2.3, §3).
* DT lane numbering: `data-lanes = <0 1 2 3>` yields the same `lane_assign = 0x3210` as the vendor
  mapping of `0x4320` (§3.1).
* The 3-phase/C-PHY register at 0x0C: vendor writes it only when `csi_3p_sel == 1`
  (C-PHY); IMX398 is D-PHY, so not needed (§5.2 of the task's item list).

---

## 7. Proven vs hypothesized

| Claim | Confidence | Evidence |
| --- | --- | --- |
| sdm660 `qcom,csid-v5.0` uses the v3.5 register map; there is no 5.0-specific header | **proven** | `msm_csid.c:1188-1193`, `oppo-msm_csid.c` same; `msm_csid_3_5_hwreg.h` values; DT compatibles |
| mainline `csid_ops_4_7` register offsets/values match vendor v5.0 for CORE_CTRL_0, LUT, CID_n_CFG, RST, TG | **proven** | §3 table vs `msm_csid.c:362-432` |
| mainline never programs CSID `IRQ_MASK`; vendor production build doesn't either | **proven** | grep over `camss-csid*.c`; `msm_csid.c:190-193` empty fallback |
| mainline's `CORE_CTRL_1` = `0x9` whereas vendor writes `0xF` | **proven** (difference), semantics **unknown** | `camss-csid-4-7.c:101-105`; `msm_csid.c:399-403` |
| lane_assign for 4 lanes = 0x3210 on both sides | **proven** | `sdm660-oppo-r11s.dts:218`; `csid_get_lane_assign()`; vendor map table |
| CAMSS_660 does not allocate/instantiate the ISPIF in pristine 7.2.3, so the graph is CSID→VFE direct | **proven** | `camss.c:5394-5401` (pristine), `camss-ispif.c:1107-1108`, `camss.c:4966-5027`; observed graph |
| ISPIF must be in the path for CSID RDI→VFE on SDM660, and its routing registers are reset today → no data can reach VFE | **code-proven** (vendor + mainline ISPIF implement RDI routing; DT provides the node; no other component routes RDI). Hardware wiring itself inferred from the vendor driver. | §5.2 |
| Missing ISPIF explains VFE-only-RESET_ACK/HALT, no SOF, no reg-update, and CSID-TPG also failing | **strong inference** (all observations consistent; TPG failure is otherwise hard to explain) | §5.3 |
| `CORE_CTRL_1[3:0]` = per-data-lane enables and 0x9 therefore breaks 4-lane | **hypothesis** (undocumented) | §6.3 |
| Bits 24–30 of vendor IRQ mask 0x7f010800 are data/error interrupts | **hypothesis** (undocumented) | §2.3 |

Tree state warning: while this report was being written, the working tree was modified by another
agent: `camss.c` now contains the `CAMSS_660` allocation from §6.1 (mtime 23:11:05), and
`camss-csid-4-7.c` gained a `camss_csid_tg_corectrl` module parameter that writes
`CORE_CTRL_0 = 3 | 0x3210<<4`, `CORE_CTRL_1 = 0x9` in TG mode (mtime 23:10:09, module rebuilt
23:11:11). So §6.1 is already in place; the remaining work is §6.2 diagnostics (and, if needed,
§6.3).

---

## 8. Test plan (one boot)

1. Rebuild with Patch 1 (§6.1) — already applied in the tree.
2. `dmesg | grep -iE 'camss|ispif'` → must show no `Failed to init ispif`. `media-ctl -p` must now
   list `msm_ispif0..3`.
3. Build the graph as in §6.1, set formats, stream 30 frames:
   ```sh
   v4l2-ctl -d /dev/video0 --stream-mmap --stream-count=30
   ```
4. Observe:
   * `/proc/interrupts`: `ispif` count increasing (new), `csid0` count (add §6.2 to see more),
     `vfe0` count.
   * `dmesg` (with §6.2 and dynamic debug): CSID `status=0x…`, `pkts/ecc/crc` counters;
     VFE `status0/status1` should gain BIT(5) (RDI0 REG_UPDATE) and BIT(29) (RDI0 SOF).
5. Interpret:
   * ISPIF IRQ fires + VFE SOF arrives → fixed.
   * ISPIF IRQ fires but VFE still silent → VFE 4.8 RDI/XBAR configuration (out of CSID scope).
   * ISPIF IRQ does not fire, CSID stats `pkts` stays 0 → CSIPHY/sensor side (PHY not delivering).
   * CSID stats increment but no ISPIF IRQ → CSID RDI output/CORE_CTRL_1 experiment (§6.3).

---

## Appendix A — vendor CSID 5.0 evidence snippets (archived copies)

`vendor-camera/xiaomi-sdm660-csid/msm_csid.c`:

* 48: `#define CSID_VERSION_V50 0x50000000`
* 75-127: `msm_csid_cid_lut()` — LUT write `cid>>2`, shift `(cid%4)*8`; `CID_n_CFG = (decode_format<<4)|0x3` at `cid_n_cfg_addr + cid*4`
* 227-260: `msm_csid_reset()` — `RST_CMD = csid_rst_stb_all` (0x7FFF), wait IRQ bit 11
* 282-436: `msm_csid_config()` — reset, clock rate on `csi_src_clk`, then core ctrl/LUT; TG path for testmode
* 362-403: `CORE_CTRL_0 = (lane_cnt-1)|(mapped_lane_assign<<4)`; `CORE_CTRL_1 = (phy_sel<<17)|0xF`
* 405-421: C-PHY/3-phase path writes `csid_3p_ctrl_0_addr` (0x0C) only when `csi_3p_sel == 1`
* 473-502: production ISR — reset-done on bit 11, clear status
* 130-158 / 190-193: IRQ mask debug path (`0x7f010800 | ((1<<lane_cnt)-1)<<20`) / empty in production
* 1188-1193: `qcom,csid-v5.0` → `csid_v3_5`

`vendor-camera/xiaomi-sdm660-csid/include/msm_csid_3_5_hwreg.h:18-63`: positional register map (see
§2.2), `csid_version = 0x30050000`, `irq_mask_val = 0x7f010800`, `phy_sel_shift = 17`,
`dl_input_sel_shift = 4`, `rst_done_irq_bitshift = 11`.

`vendor-camera/xiaomi-sdm660-csid/sdm660-camera.dtsi:139-177` and
`oppo-17011-camera.dtsi:138-176`: `csid@ca30000`, `compatible = "qcom,csid-v5.0"`,
`reg = <0xca30000 0x400>`, IRQ 296, `csi_src_clk = 310 MHz`, `csiphy_clk_src = 200 MHz`.
`oppo-17011-camera.dtsi:419-...`: `ispif@ca31000`, `compatible = "qcom,ispif-v3.0"`,
IRQ 309, `reg = <0xca31000 0xc00>, <0xca00020 0x4>`.

## Appendix B — upstream references for the RDI/ISPIF story

* mainline: `media: camss: Add support for SDM630/636/660 camera subsystem` (commit
  `9e5d158189c6`) adds `ispif_res_660`, `ispif` DT node and CAMSS_660 support in
  `camss-ispif.c`, but **not** the `camss->ispif` allocation.
* mainline: `media: camss: csid: Add support for 8x96` (commit `2a05493b5d54`) is where the 4.7
  register offsets and the TG/LUT split came from; the `0x9` value predates it (commit
  `0c277ec68561`, 2017, 8x16 CSID).
* 2026 upstream series `media: qcom: camss: Fix RDI streaming for various CSIDs`
  (patchwork 140287/140290/140293/140299, accepted) fixes the "port index vs VC" bug for CSID
  680/340/gen2/gen3; gen1 (`4-1`/`4-7`) still hard-codes VC0/CID0, which is correct only for RDI0.
* 2026 patchwork: `media: qcom: camss: csid: Scale the clocks with the CSI-2 link rate`
  (v6, id 176332) — for context only; the current `link_freq/4` formula matches what that series
  documents as the minimum, so CSID clocking is unlikely to be the blocker here.
