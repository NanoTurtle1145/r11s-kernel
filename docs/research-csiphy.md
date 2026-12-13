# OPPO R11s (SDM660) CSIPHY v3.5 逆向分析与补丁提案

- 日期：2026-12-13
- 设备/内核：OPPO R11s（OPPO_17011，SDM660），mainline 7.2.3-sdm660-NanoTurtle（`src/port-723/R11S-7.2.3-sdm660-Nan5heng`）
- 目标：把 mainline `camss-csiphy-3ph-1-0.c` 的 CSIPHY 编程与 vendor csiphy 3.5 的**真实**行为对齐；解释"IMX398 4-lane D-PHY 已 streaming，但 CSID/VFE 完全收不到包"。
- **未修改内核树**：所有工作都在 `/tmp` 下复制文件完成；主线树 `git` 状态未动。

输入文件（全部已读）：

| 文件 | 行数 | 用途 |
|---|---|---|
| `r11s-kernel-publish/vendor-camera/xiaomi-sdm660-csiphy/msm_csiphy.c` | 1929 | vendor camera_v2 CSIPHY 驱动（xiaomi sdm660，camera_v2/ais 同源代码） |
| `.../msm_csiphy.h` | 197 | `struct csiphy_reg_3ph_parms_t`（76 个成员，顺序决定位置初始化） |
| `.../msm_csiphy_3_5_hwreg.h` | 95 | `csiphy_v3_5`（4 字段）+ `csiphy_v3_5_3ph`（**64** 个位置初始化项） |
| `src/port-723/.../camss-csiphy-3ph-1-0.c` | 1290 | mainline 3ph-1.0 驱动（含此前调试改动） |
| `src/port-723/.../camss-csiphy.c` / `camss.c` | — | 上电、clk_mux、`csiphy_ops_3ph_1_0`、`csiphy_res_660` |

外部交叉验证（只用于确认结构/表没有抄错，不参与结论的唯一依据）：

- `realme-kernel-opensource/realme5-kernel-source`（sdm665，同 csiphy 3.5）：`msm_csiphy_3_5_hwreg.h` 与 `msm_csiphy.h` 的成员顺序与本地文件一致，仅 `0x15C/0x164/0x168` 三个值有平台微调（realme 是 `0x23/0x50/0x70`）。
- 同仓库 `msm_csiphy_5_0_hwreg.h`：`csiphy_v5_0_3ph` **填满了 76 个成员**，其尾部成员地址
  `{0x150,0x1dc,0x2C,0x34,0x728,0x0,0x70C,0x38,0x81c,0x700,0x724,0x24}`
  恰好等于本文件第 65..76 成员的地址规律 → 证明成员顺序与位置映射正确（见 §2.1）。
- `xiaomi-sdm660/android_kernel_xiaomi_sdm660` 的 AIS 版 `msm_csiphy.c`：`msm_csiphy_3phase_lane_config()` 与本地文件逐行一致（同样 `& 0x7`、同样 `+ 0x200*i`）。

---

## 0. 结论摘要（先看这里）

1. **逐成员还原表见 §2.1**。`csiphy_v3_5_3ph` 只有 64 个初始化项，结构体有 76 个成员；第 65..76 项在 C 语义下被零初始化（`addr=0, data=0`）。这 12 个成员是 `3ph_lnn_ctrl20/55`、`2ph_lnck_*`、`3ph_cmn_ctrl7_cphy` 等，**v3.5 的代码路径从不使用**（只有 5.0/v342 路径用）。
2. 地址规律（由表反推，全部自洽）：
   `cmn_ctrlN = 0x800 + 4N`；`lnn_ctrlN = 0x100 + 4N`（每 lane 再 `+0x200*i`）；`lnck_cfg1 = 0x700`；
   D-PHY lane 寄存器块 `0x000..0x0FF`（每 lane `+0x200*pos`）。
3. vendor 对 csiphy 3.5 有**两条互斥**的编程路径，由 userspace 经 `struct msm_camera_csiphy_params.csi_3phase` 选择（`msm_csiphy.c:812-843`）：
   - `csi_3phase == 1` → `msm_csiphy_3phase_lane_config()`：写 `0x104+4(N-1) + 0x200*i` 这一组。
     **这是 C-PHY（3 相/3-wire trio）寄存器图**：最多 3 个 trio，lane 使能编码是奇数位 `bit(2i+1)`，settle 拆成高/低字节写 `0x108/0x10C`。
   - `csi_3phase == 0` → `msm_csiphy_2phase_lane_config()`：写 `0x000/0x004/0x008/... + 0x200*pos` 这一组。
     **这是 D-PHY（2 相）寄存器图**：4 条 data lane + clock lane@0x700，使能编码是 `bit7 | bit(2*pos)`，settle 单字节写 `0x008+0x200*pos`。
4. IMX398 是 **D-PHY**（主线 DT `bus-type = <MEDIA_BUS_TYPE_CSI2_DPHY>`，且 mainline camss 在 `camss.c:4764` 直接拒绝非 D-PHY），所以真正生效的是第 2 条路径。
   **mainline `csiphy_gen1_config_lanes()` 与 vendor D-PHY 路径逐寄存器一致**：地址、值都对得上，只有 §3 列出的 4 处小差异。
5. 因此：把 `0x104..0x1CC` 那组（C-PHY 块）写进去，对 D-PHY 的 IMX398 **不可能**起作用 —— 它连 lane 使能位都和 D-PHY 不是同一套编码。这正好解释了 `docs/camera.md` 里"把 0x104 块整段写进去无效"的实验结果。
   **结论：PHY 寄存器编程基本可以排除为"完全无包"的根因。**
6. 交付**补丁 A**（§4）：仅对 `CAMSS_660` 生效的 csiphy v3.5 D-PHY 精确对齐（vendor 写序/写值 + vendor IRQ mask 值），其它 SoC 不变。已验证：`patch -p1` 干净应用、`clang -fsyntax-only`（使用该 .o 的真实编译参数）通过。
7. §5 给出仍然可疑的方向与优先级（其中"CSID 内置 test pattern 也收不到帧"这一既有证据指向 CSID→VFE，而不是 PHY）。

**证伪/证实约定**：本文所有"事实"都可由给出的文件直接读出；推断、假设都单独标注。

---

## 1. 位置初始化 → 成员映射（方法）

`msm_csiphy_3_5_hwreg.h:28` 起：

```c
struct csiphy_reg_3ph_parms_t csiphy_v3_5_3ph = {
	/*MIPI CSI PHY registers*/
	{0x814, 0x0},
	{0x818, 0x1},
	{0x188, 0x7F},
	...
};
```

`struct csiphy_reg_3ph_parms_t`（`msm_csiphy.h:69-147`）的每个成员都是 `struct csiphy_reg_t { uint32_t addr; uint32_t data; }`（`msm_csiphy.h:30-33`），因此 `{0x814, 0x0}` 是**聚合初始化**，按成员声明顺序一一对应。第 1 项 → `mipi_csiphy_3ph_cmn_ctrl5`，第 2 项 → `..._cmn_ctrl6`，第 3 项 → `..._lnn_ctrl34`，……以此类推。

只有两个初始化项不是字面量，需展开：

- `GLITCH_ELIMINATION_NUM` = `0x12`（`msm_csiphy_3_5_hwreg.h:17`）
- `ULPM_WAKE_UP_TIMER_MODE` = `2`（`msm_csiphy_3_5_hwreg.h:16`）

**注意（这一点很重要）**：初始化项有 **64** 个，结构体成员有 **76** 个。所以最后 12 个成员（`#65 3ph_lnn_ctrl20`、`#66 3ph_lnn_ctrl55`、`#67..72 2ph_*`、`#73 3ph_cmn_ctrl7_cphy`、`#74..76 2ph_lnck_*`）拿到的是 `{0,0}`。这不是笔误：v3.5 的 `msm_csiphy_3phase_lane_config()` 只用到前 48 个成员，`msm_csiphy_2phase_lane_config()` 用到 #1..#64 里的若干项，`#65/#66` 只在 **v50** 的 3-phase 函数里出现（`msm_csiphy.c:372`、`417-419`，均在 `msm_csiphy_3phase_lane_config_v50()` 内），v3.5 永远走不到。

---

## 2. 事实：还原表与 vendor 启流序列

### 2.1 `struct csiphy_reg_3ph_parms_t` 的精确成员 → 地址 → 初值表

（`#` = 位置初始化序号；"地址规律"一列是用 `cmn_ctrlN=0x800+4N` / `lnn_ctrlN=0x100+4N` 反算出来的自检，全部相符。）

| # | 成员 (去掉 mipi_csiphy_ 前缀) | addr | value | 地址规律 |
|---|---|---|---|---|
| 1 | `3ph_cmn_ctrl5` | 0x814 | 0x00 | 0x800+4×5 |
| 2 | `3ph_cmn_ctrl6` | 0x818 | 0x01 | 0x800+4×6 |
| 3 | `3ph_lnn_ctrl34` | 0x188 | 0x7F | 0x100+4×34 |
| 4 | `3ph_lnn_ctrl35` | 0x18C | 0x7F | 0x100+4×35 |
| 5 | `3ph_lnn_ctrl36` | 0x190 | 0x00 | 0x100+4×36 |
| 6 | `3ph_lnn_ctrl1` | 0x104 | 0x06 | 0x100+4×1 |
| 7 | `3ph_lnn_ctrl2` | 0x108 | 0x00 | 0x100+4×2 |
| 8 | `3ph_lnn_ctrl3` | 0x10C | 0x00 | 0x100+4×3 |
| 9 | `3ph_lnn_ctrl5` | 0x114 | 0x20 | 0x100+4×5 |
| 10 | `3ph_lnn_ctrl6` | 0x118 | 0x3E | 0x100+4×6 |
| 11 | `3ph_lnn_ctrl7` | 0x11C | 0x41 | 0x100+4×7 |
| 12 | `3ph_lnn_ctrl8` | 0x120 | 0x41 | 0x100+4×8 |
| 13 | `3ph_lnn_ctrl9` | 0x124 | 0x7F | 0x100+4×9 |
| 14 | `3ph_lnn_ctrl10` | 0x128 | 0x00 | 0x100+4×10 |
| 15 | `3ph_lnn_ctrl11` | 0x12C | 0x00 | 0x100+4×11 |
| 16 | `3ph_lnn_ctrl12` | 0x130 | 0x01 | 0x100+4×12 |
| 17 | `3ph_lnn_ctrl13` | 0x134 | 0x00 | 0x100+4×13 |
| 18 | `3ph_lnn_ctrl14` | 0x138 | 0x00 | 0x100+4×14 |
| 19 | `3ph_lnn_ctrl15` | 0x13C | 0x10 | 0x100+4×15 |
| 20 | `3ph_lnn_ctrl16` | 0x140 | 0x01 | 0x100+4×16 |
| 21 | `3ph_lnn_ctrl17` | 0x144 | 0x12 | 0x100+4×17 |
| 22 | `3ph_lnn_ctrl18` | 0x148 | 0xFE | 0x100+4×18 |
| 23 | `3ph_lnn_ctrl19` | 0x14C | 0x01 | 0x100+4×19 |
| 24 | `3ph_lnn_ctrl21` | 0x154 | 0x00 | 0x100+4×21 |
| 25 | `3ph_lnn_ctrl23` | 0x15C | 0x33 | 0x100+4×23 |
| 26 | `3ph_lnn_ctrl24` | 0x160 | 0x02 | 0x100+4×24 |
| 27 | `3ph_lnn_ctrl25` | 0x164 | 0x48 | 0x100+4×25 |
| 28 | `3ph_lnn_ctrl26` | 0x168 | 0xA0 | 0x100+4×26 |
| 29 | `3ph_lnn_ctrl27` | 0x16C | 0x17 | 0x100+4×27 |
| 30 | `3ph_lnn_ctrl28` | 0x170 | 0x41 | 0x100+4×28 |
| 31 | `3ph_lnn_ctrl29` | 0x174 | 0x41 | 0x100+4×29 |
| 32 | `3ph_lnn_ctrl30` | 0x178 | 0x3E | 0x100+4×30 |
| 33 | `3ph_lnn_ctrl31` | 0x17C | 0x00 | 0x100+4×31 |
| 34 | `3ph_lnn_ctrl32` | 0x180 | 0x00 | 0x100+4×32 |
| 35 | `3ph_lnn_ctrl33` | 0x184 | 0x7F | 0x100+4×33 |
| 36 | `3ph_lnn_ctrl51` | 0x1CC | 0x10 | 0x100+4×51 |
| 37 | `3ph_cmn_ctrl7` | 0x81C | 0x06 | 0x800+4×7 |
| 38 | `3ph_cmn_ctrl11` | 0x82C | 0xFF | 0x800+4×11 |
| 39 | `3ph_cmn_ctrl12` | 0x830 | 0xFF | 0x800+4×12 |
| 40 | `3ph_cmn_ctrl13` | 0x834 | 0xFB | 0x800+4×13 |
| 41 | `3ph_cmn_ctrl14` | 0x838 | 0xFF | 0x800+4×14 |
| 42 | `3ph_cmn_ctrl15` | 0x83C | 0x7F | 0x800+4×15 |
| 43 | `3ph_cmn_ctrl16` | 0x840 | 0xFF | 0x800+4×16 |
| 44 | `3ph_cmn_ctrl17` | 0x844 | 0xFF | 0x800+4×17 |
| 45 | `3ph_cmn_ctrl18` | 0x848 | 0xEF | 0x800+4×18 |
| 46 | `3ph_cmn_ctrl19` | 0x84C | 0xFF | 0x800+4×19 |
| 47 | `3ph_cmn_ctrl20` | 0x850 | 0xFF | 0x800+4×20 |
| 48 | `3ph_cmn_ctrl21` | 0x854 | 0xFF | 0x800+4×21 |
| 49 | `2ph_lnn_misc1` | 0x028 | 0x00 | — |
| 50 | `3ph_cmn_ctrl0` | 0x800 | 0x00 | 0x800+4×0 |
| 51 | `2ph_lnn_cfg1` | 0x000 | 0xD7 | — |
| 52 | `2ph_lnn_cfg2` | 0x004 | 0x08 | — |
| 53 | `2ph_lnn_cfg3` | 0x008 | 0x00 | — |
| 54 | `2ph_lnn_cfg4` | 0x00C | 0xA5 | — |
| 55 | `2ph_lnn_cfg5` | 0x010 | 0x52 | — |
| 56 | `2ph_lnn_cfg6` | 0x02C | 0x01 | — |
| 57 | `2ph_lnn_cfg7` | 0x030 | 0x02 | — |
| 58 | `2ph_lnn_cfg8` | 0x034 | 0x03 | — |
| 59 | `2ph_lnn_cfg9` | 0x038 | 0x01 | — |
| 60 | `2ph_lnn_ctrl15` | 0x03C | 0xB8 | — |
| 61 | `2ph_lnn_test_imp` | 0x01C | 0x0A | — |
| 62 | `2ph_lnn_test_force` | 0x014 | 0x00 | — |
| 63 | `2ph_lnn_ctrl5` | 0x000 | 0x00 | — |
| 64 | `3ph_lnck_cfg1` | 0x700 | 0xC0 | — |
| 65 | `3ph_lnn_ctrl20` | 0x000 | 0x00 | **0x000 / 0x00（越界，无初始化项）** |
| 66 | `3ph_lnn_ctrl55` | 0x000 | 0x00 | **0x000 / 0x00（越界，无初始化项）** |
| 67 | `2ph_lnn_ctrl11` | 0x000 | 0x00 | **0x000 / 0x00（越界，无初始化项）** |
| 68 | `2ph_lnn_ctrl13` | 0x000 | 0x00 | **0x000 / 0x00（越界，无初始化项）** |
| 69 | `2ph_lnck_ctrl10` | 0x000 | 0x00 | **0x000 / 0x00（越界，无初始化项）** |
| 70 | `2ph_lnn_ctrl0` | 0x000 | 0x00 | **0x000 / 0x00（越界，无初始化项）** |
| 71 | `2ph_lnck_ctrl3` | 0x000 | 0x00 | **0x000 / 0x00（越界，无初始化项）** |
| 72 | `2ph_lnn_ctrl14` | 0x000 | 0x00 | **0x000 / 0x00（越界，无初始化项）** |
| 73 | `3ph_cmn_ctrl7_cphy` | 0x000 | 0x00 | **0x000 / 0x00（越界，无初始化项）** |
| 74 | `2ph_lnck_ctrl0` | 0x000 | 0x00 | **0x000 / 0x00（越界，无初始化项）** |
| 75 | `2ph_lnck_ctrl9` | 0x000 | 0x00 | **0x000 / 0x00（越界，无初始化项）** |
| 76 | `2ph_lnn_ctrl9` | 0x000 | 0x00 | **0x000 / 0x00（越界，无初始化项）** |

**读表要点（全部为事实）**：

- `3ph_lnn_ctrlN` 的地址严格满足 `0x100 + 4N`（ctrl1=0x104 … ctrl36=0x190，ctrl51=0x1CC）。
- `3ph_cmn_ctrlN` 严格满足 `0x800 + 4N`（ctrl5=0x814、ctrl6=0x818、ctrl7=0x81C、ctrl11=0x82C … ctrl21=0x854）。
- `3ph_lnck_cfg1 = 0x700`（clock lane 块）。
- D-PHY lane 块：`2ph_lnn_cfg1=0x000`、`cfg2=0x004`、`cfg3=0x008`、`cfg4=0x00C`、`cfg5=0x010`、`test_force=0x014`、`test_imp=0x01C`、`misc1=0x028`、`cfg6=0x02C`、`cfg7=0x030`、`cfg8=0x034`、`cfg9=0x038`、`ctrl15=0x03C`。
- 第 65..76 项零初始化（见 §1 说明），其中 `#65` 若真被使用其地址应为 `0x150`、`#66` 为 `0x1DC`、`#73 3ph_cmn_ctrl7_cphy` 为 `0x81C`（与 `3ph_cmn_ctrl7` 同址，这在 5.0 表里得到印证）。

### 2.2 地址空间总览（由表 + 代码推出）

| 区域 | 地址 | 说明 |
|---|---|---|
| D-PHY lane 块 | `0x000..0x0FF`（lane pos p：`+0x200*p`） | `2ph_lnn_cfgN`，lane0 内偏移见上 |
| C-PHY（3 相）lane 块 | `0x100..0x1CC`（lane i：`+0x200*i`） | `3ph_lnn_ctrlN = 0x100+4N` |
| clock lane 块 | `0x700..0x7FF` | `3ph_lnck_cfg1 = 0x700`（D-PHY clock lane 就挂在 0x700） |
| common 块 | `0x800..0x8FF` | `3ph_cmn_ctrlN = 0x800+4N` |

`csiphy_v3_5` 的 4 个字段（`msm_csiphy_3_5_hwreg.h:21-26`）补全了 common 块里其它关键地址：

```c
struct csiphy_reg_parms_t csiphy_v3_5 = {
	.mipi_csiphy_interrupt_status0_addr = 0x8B0,
	.mipi_csiphy_interrupt_clear0_addr  = 0x858,
	.mipi_csiphy_glbl_irq_cmd_addr      = 0x828,
	.combo_clk_mask                     = 0x10,
};
```

即：status0 = `0x8B0`（= `cmn_ctrl` 区 +0xB0，与 mainline `common_status_offset=0xb0` 一致）、clear0 = `0x858`（= `cmn_ctrl22`）、IRQ command = `cmn_ctrl10`（`0x828`）、IRQ mask = `cmn_ctrl11..21`（`0x82C..0x854`，下面 `msm_csiphy_cphy_irq_config()` 写的就是这 11 个）。

### 2.3 上电 / 复位 / 释放（vendor）

**上电（`CSIPHY_INIT` → `msm_csiphy_init()`，`msm_csiphy.c:1151-1253`）** 顺序：

1. `cam_config_ahb_clk(... CAM_AHB_SVS_VOTE)`
2. `msm_camera_config_vreg()` / `msm_camera_enable_vreg()`
3. `msm_camera_clk_enable(csiphy_clk_info, num_clk, true)` —— 打开该 csiphy 节点上非 3p 的全部时钟
4. `msm_csiphy_3ph_reset()`（`msm_csiphy.c:1031`）：

   ```c
   msm_camera_io_w(0x1, base + csiphy_3ph_reg.mipi_csiphy_3ph_cmn_ctrl0.addr); /* 0x800 <- 1 */
   usleep_range(5000, 8000);
   msm_camera_io_w(0x0, base + csiphy_3ph_reg.mipi_csiphy_3ph_cmn_ctrl0.addr); /* 0x800 <- 0 */
   ```
5. `hw_version = hw_dts_version`（v3.5 **不**回读版本寄存器；只有 `CSIPHY_VERSION_V30` 才回读）

**释放（`CSIPHY_RELEASE` → `msm_csiphy_release()`，`msm_csiphy.c:1401-1412`）**：

```c
msm_camera_io_w(0x0, base + csiphy_3ph_reg.mipi_csiphy_3ph_cmn_ctrl5.addr); /* 0x814 <- 0 */
msm_camera_io_w(0x0, base + csiphy_3ph_reg.mipi_csiphy_3ph_cmn_ctrl6.addr); /* 0x818 <- 0 */
/* >= V50 时才再写 cmn_ctrl7 = 0；v3.5 不写 */
```

**启流（`CSIPHY_CFG` → `msm_csiphy_lane_config()`，`msm_csiphy.c:740`）** 顺序：

1. `lane_mask[csiphy_id] |= csiphy_params->lane_mask`
2. 设置 `csiphy_timer_src_clk` 频率（`csiphy_clk`，否则用 `csiphy_max_clk`）；若降频则按比例缩小 settle：`settle_cnt = settle_cnt / ratio`
3. **clk mux 写**（`msm_csiphy.c:792-809`）：`hw_version>=V30 && clk_mux_base && hw_version<V50` 时：
   `val &= ~0xf; val |= csid_core`（combo 且 `lane_mask & 0x18 == 0x18` 时改 `0xF0` / `csid_core<<4`）；随后 `mb()`
4. 按 `csi_3phase` 分派（`msm_csiphy.c:812-843`），`csi_3phase==1` 时**额外**打开 `csi_phy_3p_clk` + `csiphy_3p_clk_src` 两个时钟；`num_irq_registers = 20 (3ph) / 11 (2ph)`
5. 进入下面 §2.4（D-PHY）或 §2.5（C-PHY）的 lane 配置

### 2.4 D-PHY（2 相）4-lane 启流精确写序列 —— **IMX398 实际走的就是这条**

该函数是 `msm_csiphy_2phase_lane_config()`（`msm_csiphy.c:430-578`）。

**(a) lane 使能掩码（动态）**：`msm_csiphy.c:439-452`

```c
lane_mask = csiphy_params->lane_mask & 0x1f;
for (i = 0; i < MAX_DPHY_DATA_LN; i++) {
	if (mask == 0x2) {          /* bit1 == clock lane */
		if (lane_mask & mask)
			lane_enable |= 0x80;
		i--;
	} else if (lane_mask & mask)
		lane_enable |= 0x1 << (i<<1);
	mask <<= 1;
}
```

由此可确定 `lane_mask` 的位语义（**事实**，由解码逻辑唯一确定）：

| `lane_mask` 位 | 含义 | 写入 `cmn_ctrl5` 的位 |
|---|---|---|
| bit0 | data lane 0 | bit0 |
| bit1 | **clock lane** | bit7（0x80） |
| bit2 | data lane 1 | bit2 |
| bit3 | data lane 2 | bit4 |
| bit4 | data lane 3 | bit6 |

4-lane + clock 必须 `lane_mask = 0x1F` → `cmn_ctrl5 = 0xD5`（bit0/2/4/6/7）。
（mainline 用另一种描述算出来也是 `BIT(7)|BIT(0)|BIT(2)|BIT(4)|BIT(6) = 0xD5`，两者等价 —— 见 §3。）

**(b) 写的先后顺序（事实，逐行读代码得到）**

1. `cmn_ctrl5 (0x814) = lane_enable`（动态，上面算出的值）
2. `cmn_ctrl6 (0x818) = 0x01`
3. 对**每条被使能的 lane（含 clock lane）**，按下面顺序写 13 笔：

| # | 寄存器 | 表成员 | 偏移 | 值 | data pos0 | pos1 | pos2 | pos3 | clock lane |
|---|---|---|---|---|---|---|---|---|---|
| 1 | 0x030 | `2ph_lnn_cfg7` | 0x030 | 0x02 | 0x030 | 0x230 | 0x430 | 0x630 | 0x730 |
| 2 | 0x02C | `2ph_lnn_cfg6` | 0x02C | 0x01 | 0x02C | 0x22C | 0x42C | 0x62C | 0x72C |
| 3 | 0x034 | `2ph_lnn_cfg8` | 0x034 | 0x03 | 0x034 | 0x234 | 0x434 | 0x634 | 0x734 |
| 4 | 0x028 | `2ph_lnn_misc1` | 0x028 | 0x00 | 0x028 | 0x228 | 0x428 | 0x628 | 0x728 |
| 5 | 0x03C | `2ph_lnn_ctrl15` | 0x03C | 0xB8 | 0x03C | 0x23C | 0x43C | 0x63C | 0x73C |
| 6 | 0x004 | `2ph_lnn_cfg2` | 0x004 | 0x08 | 0x004 | 0x204 | 0x404 | 0x604 | 0x704 |
| 7 | 0x008 | `2ph_lnn_cfg3` | 0x008 | settle | 0x008 | 0x208 | 0x408 | 0x608 | 0x708 |
| 8 | 0x000 | `2ph_lnn_cfg1` | 0x000 | 0xD7 | 0x000 | 0x200 | 0x400 | 0x600 | 0x700 |
| 9 | lnck_cfg1 | `3ph_lnck_cfg1` | 0x700 | 0xC0 | — | — | — | — | 0x700 |
| 10 | 0x00C | `2ph_lnn_cfg4` | 0x00C | 0xA5 | 0x00C | 0x20C | 0x40C | 0x60C | 0x70C |
| 11 | 0x010 | `2ph_lnn_cfg5` | 0x010 | 0x52 | 0x010 | 0x210 | 0x410 | 0x610 | 0x710 |
| 12 | 0x038 | `2ph_lnn_cfg9` | 0x038 | 0x01 | 0x038 | 0x238 | 0x438 | 0x638 | 0x738 |
| 13 | 0x01C | `2ph_lnn_test_imp` | 0x01C | 0x0A | 0x01C | 0x21C | 0x41C | 0x61C | 0x71C |

其中 data lane pos N 的地址 = `偏移 + 0x200*N`，clock lane 的地址 = `偏移 + 0x700`；`lnck_cfg1` 只写 0x700 一次（它就是 clock lane 的 CFG1）。
**settle 计数去这里**：`2ph_lnn_cfg3` = `0x008 + 0x200*pos`，单字节（`msm_csiphy.c:497-499`）。D-PHY 路径**没有**高字节。
4. `msm_csiphy_cphy_irq_config()`（`msm_csiphy.c:77-128`）：把表里 `cmn_ctrl11..21` 的初值写回：

   `0x82C <- 0xFF`, `0x830 <- 0xFF`, `0x834 <- 0xFB`, `0x838 <- 0xFF`, `0x83C <- 0x7F`,
   `0x840 <- 0xFF`, `0x844 <- 0xFF`, `0x848 <- 0xEF`, `0x84C <- 0xFF`, `0x850 <- 0xFF`, `0x854 <- 0xFF`
5. **注意**：D-PHY 路径**不写** `cmn_ctrl7 (0x81C)`、**不写** `cmn_ctrl0 (0x800)`、**不写** `cmn_ctrl10 (0x828)`。

**combo mode（`combo_mode == 1`）的差异**（`msm_csiphy.c:461-476`）：每条 lane 的 `misc1` 值变成 `0xA`；当 `mask == combo_clk_mask`（= `0x10`，即 `lane_mask` bit4）时再 `|= 0x4` 并把该 lane 当 clock lane 处理（走 `lnck_cfg1`/`cfg4` 分支）。v3.5 非 combo 时 `misc1 = 0x00`。

### 2.5 C-PHY（3 相）启流精确写序列 —— `msm_csiphy_3phase_lane_config()`

该函数在 `msm_csiphy.c:130-305`。**它写的是 C-PHY 寄存器图**，对 D-PHY 的 IMX398 不适用；但因为任务点名要它，且它是 `0x104..0x1CC` 这组地址的权威来源，完整列出：

**(a) lane 使能**：`msm_csiphy.c:139-145`

```c
lane_mask = csiphy_params->lane_mask & 0x7;      /* 只看 3 个 bit → 3 个 trio */
while (lane_mask != 0) {
	temp = (i << 1)+1;
	lane_enable |= ((lane_mask & 0x1) << temp);  /* bit0->bit1, bit1->bit3, bit2->bit5 */
	lane_mask >>= 1; i++;
}
```
若沿用 D-PHY 的 `lane_mask = 0x1F`，则 `0x1F & 0x7 = 0x7` → `cmn_ctrl5 = 0x2A`（bit1/3/5），**与 D-PHY 的 0xD5 完全不同**。这就是"把 0x104 块写进去也没用"的直接原因之一：lane 使能位根本对不上（C-PHY 用奇数位，D-PHY 用偶数位+bit7）。

**(b) 顺序**：`cmn_ctrl5 = lane_enable` → `cmn_ctrl6 = 0x1` → 每条 lane 按下面 30 笔 → `cmn_ctrl7`（非 combo `0x6`，combo `0x2`，`msm_csiphy.c:292-300`）→ `usleep_range(10, 15)` → `msm_csiphy_cphy_irq_config()`

| # | 成员 | lane0 (基址) | 初值 | lane0 地址 | lane1 +0x200 | lane2 +0x400 |
|---|---|---|---|---|---|---|
| 1 | `3ph_lnn_ctrl21` | 0x154 | 0x00 | 0x154 | 0x354 | 0x554 |
| 2 | `3ph_lnn_ctrl23` | 0x15C | 0x33 | 0x15C | 0x35C | 0x55C |
| 3 | `3ph_lnn_ctrl26` | 0x168 | 0xA0 | 0x168 | 0x368 | 0x568 |
| 4 | `3ph_lnn_ctrl27` | 0x16C | 0x17 | 0x16C | 0x36C | 0x56C |
| 5 | `3ph_lnn_ctrl1` | 0x104 | 0x06 | 0x104 | 0x304 | 0x504 |
| 6 | `3ph_lnn_ctrl2` | 0x108 | `settle>>8` | 0x108 | 0x308 | 0x508 |
| 7 | `3ph_lnn_ctrl3` | 0x10C | `settle&0xff` | 0x10C | 0x30C | 0x50C |
| 8 | `3ph_lnn_ctrl5` | 0x114 | 0x20 | 0x114 | 0x314 | 0x514 |
| 9 | `3ph_lnn_ctrl6` | 0x118 | 0x3E | 0x118 | 0x318 | 0x518 |
| 10 | `3ph_lnn_ctrl7` | 0x11C | 0x41 | 0x11C | 0x31C | 0x51C |
| 11 | `3ph_lnn_ctrl8` | 0x120 | 0x41 | 0x120 | 0x320 | 0x520 |
| 12 | `3ph_lnn_ctrl9` | 0x124 | 0x7F | 0x124 | 0x324 | 0x524 |
| 13 | `3ph_lnn_ctrl10` | 0x128 | 0x00 | 0x128 | 0x328 | 0x528 |
| 14 | `3ph_lnn_ctrl11` | 0x12C | 0x00 | 0x12C | 0x32C | 0x52C |
| 15 | `3ph_lnn_ctrl12` | 0x130 | 0x01 | 0x130 | 0x330 | 0x530 |
| 16 | `3ph_lnn_ctrl15` | 0x13C | 0x10 | 0x13C | 0x33C | 0x53C |
| 17 | `3ph_lnn_ctrl16` | 0x140 | 0x01 | 0x140 | 0x340 | 0x540 |
| 18 | `3ph_lnn_ctrl17` | 0x144 | 0x12 | 0x144 | 0x344 | 0x544 |
| 19 | `3ph_lnn_ctrl18` | 0x148 | 0xFE | 0x148 | 0x348 | 0x548 |
| 20 | `3ph_lnn_ctrl19` | 0x14C | 0x01 | 0x14C | 0x34C | 0x54C |
| 21 | `3ph_lnn_ctrl23` | 0x15C | 0x33 | 0x15C | 0x35C | 0x55C |
| 22 | `3ph_lnn_ctrl24` | 0x160 | 0x02 | 0x160 | 0x360 | 0x560 |
| 23 | `3ph_lnn_ctrl28` | 0x170 | 0x41 | 0x170 | 0x370 | 0x570 |
| 24 | `3ph_lnn_ctrl29` | 0x174 | 0x41 | 0x174 | 0x374 | 0x574 |
| 25 | `3ph_lnn_ctrl30` | 0x178 | 0x3E | 0x178 | 0x378 | 0x578 |
| 26 | `3ph_lnn_ctrl33` | 0x184 | 0x7F | 0x184 | 0x384 | 0x584 |
| 27 | `3ph_lnn_ctrl34` | 0x188 | 0x7F | 0x188 | 0x388 | 0x588 |
| 28 | `3ph_lnn_ctrl35` | 0x18C | 0x7F | 0x18C | 0x38C | 0x58C |
| 29 | `3ph_lnn_ctrl36` | 0x190 | 0x00 | 0x190 | 0x390 | 0x590 |
| 30 | `3ph_lnn_ctrl25` | 0x164 | 0x48 | 0x164 | 0x364 | 0x564 |

lane i 的地址 = `表地址 + 0x200*i`（i = `lane_mask` 的位序号，最大 2，因为 `& 0x7`；`i=3` 的 `0x700` 区间已被 clock lane 占用，实际不可达）。
**settle 计数去这里**：`lnn_ctrl2 = 0x108+0x200*i` 写 `(settle_cnt >> 8) & 0xff`，`lnn_ctrl3 = 0x10C+0x200*i` 写 `settle_cnt & 0xff`（`msm_csiphy.c:182-187`）—— **这就是任务里说的"高/低字节分开写"**。

**为什么可以断定 3-phase 路径 = C-PHY（推断，但证据链很强）**：

1. 3-phase 路径不区分 clock lane，也不写 `lnck_cfg1`/`CLOCK_OFFSET (0x700)` —— C-PHY 用 trio，没有独立 clock lane。
2. 3-phase 路径最多 3 条（`& 0x7`），且寄存器块正好 3 组（0x100/0x300/0x500）+ clock 块 0x700 —— C-PHY 官方就是 1~3 trio。
3. v5.0 的 3-phase 函数会写 `mipi_csiphy_3ph_cmn_ctrl7_cphy`（名字里带 `_cphy`，`msm_csiphy.c:330-333`）和 `lnn_ctrl20/55` —— 都是 C-PHY 专用项。
4. 3-phase 路径的 `lane_enable` 编码是奇数位，与 D-PHY 的偶数位+bit7 互补，符合"同一寄存器的两种 PHY 模式"。

### 2.6 settle count 的两种写法（对比）

| 模式 | 目标寄存器 | 地址 | 值 |
|---|---|---|---|
| D-PHY | `2ph_lnn_cfg3` | `0x008 + 0x200*pos` | `settle_cnt & 0xff`（单字节） |
| D-PHY | （clock lane） | `0x708` | `settle_cnt & 0xff` |
| C-PHY | `3ph_lnn_ctrl2` | `0x108 + 0x200*i` | `(settle_cnt >> 8) & 0xff` |
| C-PHY | `3ph_lnn_ctrl3` | `0x10C + 0x200*i` | `settle_cnt & 0xff` |

---

## 3. mainline 对比（`csiphy_lanes_enable()` / `csiphy_gen1_config_lanes()`）

mainline 对 `CAMSS_660` 走 `csiphy_is_gen2()==false` → `csiphy_gen1_config_lanes()`（`camss-csiphy-3ph-1-0.c:1025-1085`）。逐项对照 §2.4 的 vendor D-PHY 序列：

### 3.1 完全一致的部分（事实）

| 项目 | mainline | vendor D-PHY |
|---|---|---|
| lane 块地址 | `CSIPHY_3PH_LNn_CFGx(l)`，`l = pos*2`，clock `l=7`（0x700） | 同（`0x200*pos`、0x700） |
| `cmn_ctrl5` 使能位 | `BIT(7) \| BIT(pos*2)` → 4-lane 0xD5 | `0x80` for clock + 偶数位 → 4-lane 0xD5 |
| `cmn_ctrl6` | `COMMON_PWRDN_B (BIT0)` = 0x1 | 0x01 |
| CFG1 (data) | `0xC0\|0x17` = **0xD7** | 0xD7 |
| CFG2 | `LP_REC_EN_INT (BIT3)` = **0x08** | 0x8 |
| CFG3 | settle_cnt | settle_cnt |
| CFG4 (clock) | `T_HS_CLK_MISS_660` = **0xA5** | 0xA5 |
| CFG5 | `T_HS_DTERM\|HS_REC_EQ_FQ_INT` = **0x52** | 0x52 |
| CFG6 | `SWI_FORCE_INIT_EXIT` = **0x01** | 0x1 |
| CFG7 | `SWI_T_INIT` = **0x02** | 0x2 |
| CFG8 | `SWI_SKIP_WAKEUP\|SKEW_FILTER_ENABLE` = **0x03** | 0x3 |
| CFG9 | `SWI_T_WAKEUP` = **0x01** | 0x1 |
| TEST_IMP | `HS_TERM_IMP` = **0x0A** | 0xA |
| CTRL15 | `SWI_SOT_SYMBOL` = **0xB8** | 0xB8 |
| lnck_cfg1 (clock) | 循环里先写 0xD7 到 0x700，循环后覆盖成 **0xC0**（`CSIPHY_3PH_LNn_CFG1_SWI_REC_DLY_PRG` = BIT7\|BIT6） | 只写 0xC0 |
| clk mux | `val &= ~0xf; val |= csid_id; wmb();` | `val &= ~0xf; val |= csid_core; mb();` |
| reset | `CTRL0 <- 1; usleep(5000,8000); CTRL0 <- 0` | 同 |
| 释放 | `lanes_disable()`: ctrl5=0、ctrl6=0 | 同 |

### 3.2 mainline 写得不一致 / 没写的寄存器（**这是全部差异**）

| # | 寄存器 | mainline | vendor（v3.5 D-PHY） | 影响评估 |
|---|---|---|---|---|
| D1 | `MISC1` clock lane `0x728` | **0x04**（`LNn_MISC1_IS_CLKLANE`） | **0x00**（`2ph_lnn_misc1 = {0x28,0x00}`） | 未知；vendor 值为 0，mainline 多写 bit2 |
| D2 | `MISC1` data lane `0x028/0x228/0x428/0x628` | **不写** | 每 lane 写 0x00 | 若复位值为 0 则等价 |
| D3 | `cmn_ctrl11..21`（IRQ mask，`0x82C..0x854`） | **全 0**（"disable all interrupts"） | `FF FF FB FF 7F FF FF EF FF FF FF` | 只影响 PHY 中断，不影响数据通路 |
| D4 | `cmn_ctrl7 (0x81C)` | 写 **0x02** | **不写**（只有 C-PHY 路径写 0x6/0x2；3.5 表默认 0x6） | 未知；最大嫌疑项之一，见 §5 H5 |
| D5 | `cmn_ctrl0 (0x800)` | 还写了一次 0x00 | 启流时不写（只在 reset 时 1→0） | 无害 |
| D6 | 写序 | CFG1→CFG2→CFG3→CFG5→CFG6→CFG7→CFG8→CFG9→TEST_IMP→CTRL15 | CFG7→CFG6→CFG8→MISC1→CTRL15→CFG2→CFG3→[CFG1/lnck+CFG4]→CFG5→CFG9→TEST_IMP | 模拟前端上电序，保守起见按 vendor 顺序 |
| D7 | `3ph_lnn_ctrl1..36 (0x100..)` | **完全不写** | D-PHY 模式下也不写（只在 C-PHY 模式写） | 无影响（C-PHY 专用） |

> 结论：**除 D1/D3/D4 外，mainline 的 PHY 编程和 vendor 一样。** 一个"寄存器没配对"的说法无法解释"一个包都没有"，尤其是 D1/D3 与数据通路无关。

### 3.3 另一个 mainline-only 的行为

`csiphy_hw_version_read()`（`camss-csiphy-3ph-1-0.c:924`）会先写 `cmn_ctrl6 = SHOW_REV_ID (BIT1)` 再读 status12..15。vendor 对 v3.5 直接用 DT 里的版本号，不读。mainline 随后在 `csiphy_lanes_enable()` 里重写 `cmn_ctrl6 = 0x1`，**功能上无害**，但如果要 100% 对齐 vendor，可在 660 上跳过。

---

## 4. 补丁 A：CAMSS_660-only csiphy v3.5 D-PHY 精确对齐

### 4.1 改动内容

1. 新增 `csiphy_gen1_config_lanes_v35()`：按 vendor `msm_csiphy_2phase_lane_config()` 的**写序和写值**重写 660 的 D-PHY lane 编程（CFG7→CFG6→CFG8→MISC1→CTRL15→CFG2→CFG3→[CFG1|lnck_cfg1+CFG4]→CFG5→CFG9→TEST_IMP；`MISC1` 一律 0x00；clock lane 不再先写 0xD7）。
2. `csiphy_gen1_config_lanes()` 开头对 `CAMSS_660` 分流到新函数，其它 SoC 行为不变。
3. `csiphy_lanes_enable()` 里 IRQ mask 寄存器（`cmn_ctrl11..21`）在 660 上写 vendor v3.5 的 11 个值，其它 SoC 仍写 0。

**没有改**的（保守）：`cmn_ctrl7 = 0x02`（D4）、`cmn_ctrl0 = 0`（D5）保留原样，作为 §5 的 A/B 实验项。如果只想做"最小改动"，删掉第 3 条（IRQ mask）也一样能编译、能跑。

### 4.2 验证

- `patch -p1 --dry-run` 干净通过；`patch -p1` 后与原目标文件逐字节一致。
- 用该文件自己的 `.o.cmd` 里记录的真实编译参数（clang, arm64, `-fsyntax-only`）检查：**0 error / 0 warning**（原始文件同样 0/0，作为基线）。

### 4.3 unified diff（相对 `drivers/media/platform/qcom/camss/camss-csiphy-3ph-1-0.c` 当前内容）

```diff
--- a/drivers/media/platform/qcom/camss/camss-csiphy-3ph-1-0.c	2026-12-13 23:13:20.628458042 +0800
+++ b/drivers/media/platform/qcom/camss/camss-csiphy-3ph-1-0.c	2026-12-13 23:13:20.630741324 +0800
@@ -1022,6 +1022,84 @@
 	return settle_cnt;
 }
 
+/*
+ * csiphy_gen1_config_lanes_v35 - Program the CSIPHY 3.5 D-PHY lanes
+ * @csiphy: CSIPHY device
+ * @cfg: CSIPHY configuration
+ * @settle_cnt: settle count
+ *
+ * This reproduces, write for write, what the vendor camera driver does in
+ * msm_csiphy_2phase_lane_config() for csiphy-v3.5 hardware, using the
+ * values of csiphy_v3_5_3ph[] from msm_csiphy_3_5_hwreg.h.
+ *
+ * Per lane (data lane position N at 0x200 * N, clock lane at 0x700):
+ *
+ *	#1	LNn_CFG7   (0x030) = 0x02
+ *	#2	LNn_CFG6   (0x02c) = 0x01
+ *	#3	LNn_CFG8   (0x034) = 0x03
+ *	#4	LNn_MISC1  (0x028) = 0x00
+ *	#5	LNn_CSI_LANE_CTRL15 (0x03c) = 0xb8
+ *	#6	LNn_CFG2   (0x004) = 0x08
+ *	#7	LNn_CFG3   (0x008) = settle_cnt
+ *	#8	LNn_CFG1   (0x000) = 0xd7	(data lanes)
+ *		lnck_cfg1  (0x700) = 0xc0	(clock lane, same register)
+ *	#9	LNn_CFG4   (0x00c) = 0xa5	(clock lane only)
+ *	#10	LNn_CFG5   (0x010) = 0x52
+ *	#11	LNn_CFG9   (0x038) = 0x01
+ *	#12	LNn_TEST_IMP (0x01c) = 0x0a
+ *
+ * The differences against the generic gen-1 sequence are the write order,
+ * MISC1 being written with 0x00 on every lane (the generic code only
+ * writes MISC1 = IS_CLKLANE = 0x04 on the clock lane) and the clock lane
+ * never seeing the 0xd7 data-lane LNn_CFG1 value.
+ */
+static void csiphy_gen1_config_lanes_v35(struct csiphy_device *csiphy,
+					 struct csiphy_config *cfg,
+					 u8 settle_cnt)
+{
+	struct csiphy_lanes_cfg *c = &cfg->csi2->lane_cfg;
+	int i, l;
+
+	for (i = 0; i <= c->num_data; i++) {
+		bool clk = (i == c->num_data);
+
+		l = clk ? 7 : c->data[i].pos * 2;
+
+		writel_relaxed(0x02, csiphy->base + CSIPHY_3PH_LNn_CFG7(l));
+		writel_relaxed(CSIPHY_3PH_LNn_CFG6_SWI_FORCE_INIT_EXIT,
+			       csiphy->base + CSIPHY_3PH_LNn_CFG6(l));
+		writel_relaxed(CSIPHY_3PH_LNn_CFG8_SWI_SKIP_WAKEUP |
+			       CSIPHY_3PH_LNn_CFG8_SKEW_FILTER_ENABLE,
+			       csiphy->base + CSIPHY_3PH_LNn_CFG8(l));
+		writel_relaxed(0x00, csiphy->base + CSIPHY_3PH_LNn_MISC1(l));
+		writel_relaxed(CSIPHY_3PH_LNn_CSI_LANE_CTRL15_SWI_SOT_SYMBOL,
+			       csiphy->base +
+			       CSIPHY_3PH_LNn_CSI_LANE_CTRL15(l));
+		writel_relaxed(CSIPHY_3PH_LNn_CFG2_LP_REC_EN_INT,
+			       csiphy->base + CSIPHY_3PH_LNn_CFG2(l));
+		writel_relaxed(settle_cnt,
+			       csiphy->base + CSIPHY_3PH_LNn_CFG3(l));
+		if (clk) {
+			/* LNn_CFG1 of the clock lane and lnck_cfg1 share 0x700 */
+			writel_relaxed(0xc0, csiphy->base +
+				       CSIPHY_3PH_LNn_CFG1(l));
+			writel_relaxed(CSIPHY_3PH_LNn_CFG4_T_HS_CLK_MISS_660,
+				       csiphy->base + CSIPHY_3PH_LNn_CFG4(l));
+		} else {
+			writel_relaxed(CSIPHY_3PH_LNn_CFG1_SWI_REC_DLY_PRG |
+				       0x17,
+				       csiphy->base + CSIPHY_3PH_LNn_CFG1(l));
+		}
+		writel_relaxed(CSIPHY_3PH_LNn_CFG5_T_HS_DTERM |
+			       CSIPHY_3PH_LNn_CFG5_HS_REC_EQ_FQ_INT,
+			       csiphy->base + CSIPHY_3PH_LNn_CFG5(l));
+		writel_relaxed(CSIPHY_3PH_LNn_CFG9_SWI_T_WAKEUP,
+			       csiphy->base + CSIPHY_3PH_LNn_CFG9(l));
+		writel_relaxed(CSIPHY_3PH_LNn_TEST_IMP_HS_TERM_IMP,
+			       csiphy->base + CSIPHY_3PH_LNn_TEST_IMP(l));
+	}
+}
+
 static void csiphy_gen1_config_lanes(struct csiphy_device *csiphy,
 				     struct csiphy_config *cfg,
 				     u8 settle_cnt)
@@ -1030,6 +1108,13 @@
 	int i, l = 0;
 	u8 val;
 
+	/* CAMSS_660 uses the csiphy-v3.5 PHY; program its D-PHY block the
+	 * way the vendor driver does. */
+	if (csiphy->camss->res->version == CAMSS_660) {
+		csiphy_gen1_config_lanes_v35(csiphy, cfg, settle_cnt);
+		return;
+	}
+
 	for (i = 0; i <= c->num_data; i++) {
 		if (i == c->num_data)
 			l = 7;
@@ -1199,10 +1284,25 @@
 	else
 		csiphy_gen1_config_lanes(csiphy, cfg, settle_cnt);
 
-	/* IRQ_MASK registers - disable all interrupts */
-	for (i = 11; i < 22; i++) {
-		writel_relaxed(0, csiphy->base +
-			       CSIPHY_3PH_CMN_CSI_COMMON_CTRLn(regs->offset, i));
+	/* IRQ_MASK registers */
+	if (csiphy->camss->res->version == CAMSS_660) {
+		/* csiphy v3.5 masks, i.e. csiphy_v3_5_3ph cmn_ctrl11..cmn_ctrl21 */
+		static const u8 v35_irq_mask[11] = {
+			0xff, 0xff, 0xfb, 0xff, 0x7f, 0xff,
+			0xff, 0xef, 0xff, 0xff, 0xff,
+		};
+
+		for (i = 0; i < ARRAY_SIZE(v35_irq_mask); i++)
+			writel_relaxed(v35_irq_mask[i], csiphy->base +
+				       CSIPHY_3PH_CMN_CSI_COMMON_CTRLn(regs->offset,
+								       11 + i));
+	} else {
+		/* disable all interrupts */
+		for (i = 11; i < 22; i++) {
+			writel_relaxed(0, csiphy->base +
+				       CSIPHY_3PH_CMN_CSI_COMMON_CTRLn(regs->offset,
+								       i));
+		}
 	}
 
 	/* r11s debug: what actually landed in the PHY */
```

> 注意：diff 的上下文包含内核树里已有的调试代码（`camss_csiphy_clk_mux_val` module param、`dev_info` 打印、`CFG4_T_HS_CLK_MISS_660`），所以行号只对当前这棵树有效。如果上游文件不一样，按 §4.1 的三条改动手工插入即可。

### 4.4 如果只想改一行做 A/B（§5 H5）

把 `csiphy_lanes_enable()` 里的

```c
	val = 0x02;
	writel_relaxed(val, csiphy->base +
		       CSIPHY_3PH_CMN_CSI_COMMON_CTRLn(regs->offset, 7));
```

用 `if (csiphy->camss->res->version != CAMSS_660)` 包起来（vendor D-PHY 路径不写 `cmn_ctrl7`）。这是当前证据下最值得试的单点。

---

## 5. 仍然可疑的方向（按优先级，含依据）

> 前提：§3 已证明 PHY 寄存器编程与 vendor 等价；且 `docs/camera.md` 记录 **CSID 内置 test pattern 也收不到帧**（该测试绕开 sensor/PHY）——这直接把嫌疑指向 CSID→VFE。

**H1（排除）：CSIPHY 寄存器模型用错（3ph-1.0 vs 3.5）**
依据：§3 的逐寄存器比对；`csiphy_v3_5` 的 status/clear/irq/mask 地址与 mainline 的 `common_status_offset=0xb0`、`i+22` clear 完全吻合。**结论：不是根因。** 补丁 A 只是把残差抹平。

**H2（最高优先级）：CSID → VFE 的数据通路**
依据：camera.md 记录 test pattern 无帧；VFE 只收到 RESET_ACK/BUS_BDG_HALT_ACK；ISR 掩码正确；CSID 只有 reset ack。
具体嫌疑：a) `sdm660.dtsi` 无 ispif 节点但 `ispif_res_660` 存在（CSID→ISPIF→VFE 路由缺失）；b) `csid_ops_4_7`/`vfe_ops_4_8` 与实测 CSID 5.0.0 / VFE 8.0.3 的代次是否匹配；c) VFE 侧 `VFE_0_BUS_CMD`/reg_update 的实际落点。
建议实验：在 CSID test pattern 路径下 dump CSID `0x??` 输出端口选择寄存器 + VFE 的 `bus_cmd`/`irq_mask`；对照 vendor 的 csid/vfe 寄存器序列。

**H3：csiphy 时钟集与 vendor 不一致**
依据：camera.md 记录 vendor csiphy 节点 15 个时钟，mainline `csiphy_res_660` 只启用 6 个（`top_ahb, ispif_ahb, ahb, csiphy0_timer, csi0_phy, csiphy_ahb2crif`）。
建议：把 vendor DTB 的 csiphy0 `clocks`/`clock-names`/`qcom,clock-rates` 与 `sdm630.dtsi` 逐项对照，尤其 `csiphy_clk_src`（camera.md 提到 384MHz）是否在 mainline 侧根本不存在/没开。注意 mainline 的 `csi0_phy` 对应的就是 `CAMSS_CSI0_CLK`。

**H4：settle 计数值语义**
依据：vendor 的 settle 来自 userspace（`csiphy_params->settle_cnt`），mainline 自己按 `t_hs_settle/timer_period - 6` 算（`csiphy_settle_cnt_calc`，269.333MHz、1476Mbps/lane → 17）。两者可能差几拍。camera.md 记录 17 无效，但没试过用 vendor 实际下发的值（需要从 `libmmcamera_imx398.so` 里取，或扫 0..40）。**低优先级**（test pattern 失败已说明 PHY 不在关键路径上）。

**H5：`cmn_ctrl7 = 0x02`**
依据：vendor D-PHY 路径完全不写 `cmn_ctrl7`；3.5 表默认值是 `0x6`；5.0 表里这个寄存器叫 `3ph_cmn_ctrl7_cphy`。mainline 对 gen1/gen2 都写 0x02。做 §4.4 的一行 A/B。

**H6：C-PHY 误入**
已验证 mainline 根本不支持 C-PHY（`camss.c:4764` 拒绝非 D-PHY），且 IMX398 是 D-PHY，所以 `0x104` 块绝不该写。**不要再往 0x104 块投入时间。**

---

## 6. 附：如何复现本文的表格

```sh
cd r11s-kernel-publish/vendor-camera/xiaomi-sdm660-csiphy
python3 - <<'EOF'
import re
h=open('msm_csiphy.h').read()
members=re.findall(r'struct csiphy_reg_t\s+(\w+);',
    re.search(r'struct csiphy_reg_3ph_parms_t \{(.*?)\n\};', h, re.S).group(1))
hw=open('msm_csiphy_3_5_hwreg.h').read()
body=re.search(r'csiphy_v3_5_3ph = \{(.*?)\n\};', hw, re.S).group(1)
inits=[]
for m in re.finditer(r'\{([^}]*)\}', body):
    p=[x.strip() for x in m.group(1).split(',')]
    v=p[1]
    v=0x12 if v.startswith('GLITCH') else (2 if v.startswith('ULPM') else int(v,16))
    inits.append((int(p[0],16),v))
print(len(members), len(inits))
for i,(name,(a,v)) in enumerate(zip(members,inits)):
    print(i+1, name, hex(a), hex(v))
EOF
```

应用补丁：

```sh
cd <kernel-tree>
patch -p1 --dry-run < docs/patches/csiphy-v35-dphy.patch   # 先 dry-run
patch -p1 < docs/patches/csiphy-v35-dphy.patch
```
