# S5K2P7 → CSIPHY0 → CSID0 → ISPIF0 → VFE0_RDI0 数据通路审查

- 时间：2026-12-14 23:50（离线源码审查，未动手机、未改内核树）
- 内核树：`/home/nt/项目/r11s-mainline/src/port-723/R11S-7.2.3-sdm660-Nan5heng`
- 已知现象：S5K2P7 寄存器读回正常、`0x0100=1`；CSIPHY 无 IRQ / status 全 0；
  CSID 仅 `IRQ_STATUS=0x800`（reset done）；VFE SOF timeout；
  **CSID 内置 testgen 经同一 CSID→ISPIF→VFE 能出帧**。
- 注意：审查期间 `drivers/media/i2c/s5k2p7.c` 在 23:31 被并行修改过，下面的行号按
  23:50 当前文件快照；改动前请以函数名定位。camss 文件自 22:53 后未变。

---

## 0. 结论速览（按优先级）

| 优先级 | 问题 | 位置 | 置信度 | 修复后能说明什么 |
|---|---|---|---|---|
| **P0** | `&camss` 没有 `vdda-supply`/`vdd_sec-supply`，CSID 拿到的是 dummy regulator；MIPI CSI 1.2V/0.925V 模拟电源没有向 regulator 框架投票 | `arch/arm64/boot/dts/qcom/sdm660-oppo-r11s.dts:197-205` | 高（缺属性是事实；是根因的概率高） | CSIPHY 开始收到 lane/出现 IRQ、CSID 有包，则根因是 MIPI 模拟电源没开 |
| **P0/P1** | 本地新加的 `csiphy_gen1_config_lanes_v35()` 把 **clock lane 的 `MISC1` 写成 0**；vendor 运行时写 **4 (`IS_CLKLANE`)**，mainline 通用 gen1 路径也写 4 | `drivers/media/platform/qcom/camss/camss-csiphy-3ph-1-0.c:1074` | 高（实现与 vendor/mainline 都冲突）；是根因概率中高 | clock lane 被当作数据 lane、PHY 收不到 D-PHY 时钟；改回 4 后出现 lane 活动即坐实 |
| **P1** | CSID 4.7 驱动从不写 `IRQ_MASK(0x68)`，看不到任何 lane overflow / ECC / CRC / 数据中断；`IRQ_STATUS` 不能用于区分“PHY 没给”和“CSID 没解码” | `camss-csid-4-7.c:34, 104-147` | 高（缺失是事实） | 不是根因，但能让下一次开机直接定位断点 |
| **P2** | v35 路径把 `cmn_ctrl7=0x06` 写在 lane 配置**之前**；vendor 是 lane 配置**之后**再写 | `camss-csiphy-3ph-1-0.c:1274-1286` | 中低 | 若是模拟前端上电时序问题，把 ctrl7 移到 lane 之后即可 |
| **P2** | 一旦 PHY 有数据但 CSID 仍无包，A/B 把 `csi0` 时钟从 200MHz 提到 310MHz（vendor 就是 310MHz） | `camss.c:896-897`（另 924-925、952-953） | 低-中 | 200MHz 对 744MHz link 只是刚好过 `link_freq/4*1.05` 阈值；310MHz 有效说明 CSID 带宽边缘 |
| **P2** | 传感器实际 link 是 1488 Mbps/lane = **744MHz**（MTK 源码明确写 1488Mbps/lane），驱动写的是 738MHz | `drivers/media/i2c/s5k2p7.c:417-419` | 低（不改 bucket：仍 200MHz/120MHz/settle=17） | 仅精确性；若后续卡在时钟阈值边缘才有意义 |
| **P2** | 传感器 endpoint `data-lanes=<0 1 2 3>` 不符合 1-based 约定（CSIPHY endpoint 才用 0-based）；当前驱动只看 `num_data_lanes`，无功能影响 | `sdm660-oppo-r11s.dts:1262-1265` | 低 | 规范/以后换驱动时避免踩坑；改成 `<1 2 3 4>` |
| **P2** | MCLK 的 `assigned-clocks` 指向 gate `CAMSS_MCLK0_CLK`，工作板都指向源 `MCLK0_CLK_SRC`；gate 有 `CLK_SET_RATE_PARENT` 理论等价，但值得读回确认 | `sdm660-oppo-r11s.dts:1247-1250` | 低 | 若 `dmesg` 的 `MCLK =` 不是 24000000 / `clk_summary` 不是 24MHz，sensor PLL 全错、自然无 MIPI 输出 |

> 如果只做一件事：先补 `vdda-supply`/`vdd_sec-supply`。
> 如果做两件事：再修 clock lane 的 `MISC1=4`。
> 这两个不依赖任何推测性的硬件行为，都是与 binding / vendor 代码 / 工作板配置的直接
> 不一致。

---

## 1. P0：`&camss` 缺 MIPI CSI 模拟电源（`vdda` / `vdd_sec`）

### 1.1 事实

1. **binding 明确把 `vdda-supply` 列为 required**：
   `Documentation/devicetree/bindings/media/qcom,sdm660-camss.yaml:225-239`
   ```
   vdda-supply:
     description:
       Definition of the regulator used as analog power supply.
   required:
     - ...
     - vdda-supply
   ```
2. **驱动确实消费两路 regulator**：`camss.c:882-889`（`csid_res_660`）
   ```
   .regulators = {
       { .supply = "vdda", .init_load_uA = 0 },
       { .supply = "vdd_sec", .init_load_uA = 0 }
   },
   ```
   `msm_csid_subdev_init()` 在 `camss->dev`（即 `&camss` 节点）上做
   `devm_regulator_bulk_get_const()`。
3. **r11s 的 `&camss` 没有这两行**：`sdm660-oppo-r11s.dts:197-205` 只有
   `status`、`power-domains`、`ports`。整份 DTS 里 `vdda-supply` 只出现在
   `&mdss_dsi0`（第 719 行）。
4. **缺 supply 不会 probe 失败，而是 dummy**：
   `drivers/regulator/core.c:2457`：`dev_warn(dev, "supply %s not found, using dummy regulator\n", id)`；
   所以相机栈照常起来、CSID 数字逻辑（含 testgen）能工作，但 PM660 L1 / PM660L L1
   没有任何 camera consumer 去 `regulator_enable()`。
5. **所有能出图的 SDM660 板都显式给了这两路**（sdm660-mainline PR #264 whyred /
   PR #267 jasmine / PR #270）：
   ```
   &camss {
       vdda-supply = <&vreg_l1a_1p225>;     /* PM660 L1, 1.225V  */
       vdd_sec-supply = <&vreg_l1b_0p925>;  /* PM660L L1, 0.925V */
   ```
   它们与 vendor 的 OPPO 17011 相机 DTS 完全对应：
   `vendor-camera/xiaomi-sdm660-csid/oppo-17011-camera.dtsi:145-148`
   ```
   qcom,csi-vdd-voltage = <1200000>;
   qcom,mipi-csi-vdd-supply = <&pm660_l1>;
   vdd_sec-supply = <&pm660l_l1>;
   ```
   在 jason.dts 里 `vreg_l1a_1p225` 来自 `regulators-1`（`qcom,rpm-pm660-regulators`），
   `vreg_l1b_0p925` 来自 `regulators-0`（`qcom,rpm-pm660l-regulators`）：
   `sdm660-xiaomi-jason.dts:358,391,454,495`。
6. **为什么 testgen 能过、sensor 不能**：testgen 在 CSID 内部注入数字包，不走
   CSIPHY 的 MIPI 模拟前端；`vdda` 正是 binding 说的 "analog power supply"。
   CSIPHY 自己没有 regulator（`csiphy_res_660.regulators = {}`，`camss.c:826`），
   硬件上这张 1.2V MIPI CSI 模拟电源由 CSID 节点统一使能（vendor 亦如此）。
   缺了它，PHY 模拟前端没电 → 看不到 lane、无 IRQ、CSID 收不到包；但 CSID 数字
   TG 仍能出帧。这个组合与当前现象完全吻合。

### 1.2 要试的改动（DTS）

文件：`arch/arm64/boot/dts/qcom/sdm660-oppo-r11s.dts:197`

```diff
 &camss {
 	status = "okay";
 
+	/*
+	 * PM660 L1 1.225V  = MIPI CSI analog rail (vendor qcom,mipi-csi-vdd-supply)
+	 * PM660L L1 0.925V = CSID secondary supply (vendor vdd_sec-supply)
+	 * Required by csid_res_660.regulators; without these the CSID driver gets
+	 * dummy regulators and the CSIPHY analog front-end stays unpowered.
+	 */
+	vdda-supply = <&vreg_l1a_1p225>;
+	vdd_sec-supply = <&vreg_l1b_0p925>;
+
 	/* camss_top_ahb_clk 由 CAMSS_TOP_GDSC 门控 ... */
 	power-domains = <&mmcc CAMSS_VFE0_GDSC>,
```

### 1.3 判断标准

- 开机后 `dmesg | grep -E "vdda|vdd_sec|dummy regulator"` 不再出现
  `supply vdda not found, using dummy regulator` /
  `supply vdd_sec not found, using dummy regulator`。
- 若补上后 CSIPHY 出现中断、CSID 的 `IRQ_STATUS` 不再是只有 `0x800`、VFE 收到 SOF，
  则根因就是这两路模拟电源。
- 注意：如果测试时屏幕是亮的，`&mdss_dsi0` 也会用这两路（`sdm660-oppo-r11s.dts:718-719`），
  rail 可能被显示“顺带”打开；headless/息屏时就会掉。无论亮屏与否都应补，不能依赖显示。
  可看 `/sys/kernel/debug/regulator/regulator_summary` 里
  `vreg_l1a_1p225` / `vreg_l1b_0p925` 的 enable count 验证。

---

## 2. P0/P1：CSIPHY v3.5 D-PHY 的 clock lane `MISC1` 被写成 0（应为 4）

### 2.1 事实

- `camss-csiphy-3ph-1-0.c:1056-1101` 的 `csiphy_gen1_config_lanes_v35()` 第 1074 行：
  ```c
  writel_relaxed(0x00, csiphy->base + CSIPHY_3PH_LNn_MISC1(l));
  ```
  对 4 条 data lane 和 1 条 clock lane **都写 0**。
- 但 vendor 的 `msm_csiphy_2phase_lane_config()` 是**运行时按 lane 类型赋值**的
  （`vendor-camera/xiaomi-sdm660-csiphy/msm_csiphy.c:459-499`）：
  ```c
  if (mask == 0x2) {          /* lane_mask bit1 = clock lane */
      val = 4;                /* IS_CLKLANE */
      offset = CLOCK_OFFSET;  /* 0x700 */
      clk_lane = 1;
      i--;
  } else {
      offset = 0x200 * i;
      val = 0;                /* data lane */
      clk_lane = 0;
  }
  ...
  msm_camera_io_w(val, csiphybase + ...mipi_csiphy_2ph_lnn_misc1.addr + offset);
  ```
  `misc1.addr = 0x28` → data lane `0x028/0x228/0x428/0x628 = 0`，**clock lane `0x728 = 4`**。
- `msm_csiphy_3_5_hwreg.h:78` 的 `{0x28, 0x0}` 只是表里的 data-lane 初值，**不是**
  clock lane 运行值。旧版 `docs/research-csiphy.md` §3.2 的 D1 结论（“vendor 值为 0，
  mainline 多写 bit2”）只看了表、漏了 `msm_csiphy_2phase_lane_config()` 里的
  `val = 4`；这里应更正。
- mainline 的通用 gen1 路径 `camss-csiphy-3ph-1-0.c:1168-1169` 也写
  `CSIPHY_3PH_LNn_MISC1_IS_CLKLANE`（BIT(2)=4）到 clock lane（l=7）。
- sdm660-mainline 的 7.3.y 和 PR #270 分支**没有** `_v35` 这套重写，Jasmine /
  Whyred / Tulip 都是用通用 `csiphy_gen1_config_lanes()` 出图的；它们没有额外的
  SDM660 CSIPHY 初始化。也就是说，本地这次 v35 重写是唯一把 clock lane `MISC1`
  从 4 改成 0 的改动。
- 物理含义：clock lane 块（0x700）必须置 `IS_CLKLANE`，否则 PHY 不把它当 D-PHY
  时钟 lane，D-PHY 时钟恢复/解串不启动，表现就是“没有 lane 活动、无 IRQ、status 0”。
  这与当前症状高度一致。

### 2.2 要试的改动（最小修复）

文件：`drivers/media/platform/qcom/camss/camss-csiphy-3ph-1-0.c:1074`

```diff
-		writel_relaxed(0x00, csiphy->base + CSIPHY_3PH_LNn_MISC1(l));
+		writel_relaxed(clk ? CSIPHY_3PH_LNn_MISC1_IS_CLKLANE : 0x00,
+			       csiphy->base + CSIPHY_3PH_LNn_MISC1(l));
```

同时把函数上方注释第 1040 行附近
`#4 LNn_MISC1 (0x028) = 0x00` 改成 “data lane 0x00 / clock lane 0x04”。

### 2.3 备选：直接退回通用 gen1 路径

如果不想保留 v35 特化：`camss-csiphy-3ph-1-0.c:1111-1116`

```diff
 	/* CAMSS_660 uses the csiphy-v3.5 PHY; program its D-PHY block the
 	 * way the vendor driver does. */
-	if (csiphy->camss->res->version == CAMSS_660) {
-		csiphy_gen1_config_lanes_v35(csiphy, cfg, settle_cnt);
-		return;
-	}
+	if (false) {
+		csiphy_gen1_config_lanes_v35(csiphy, cfg, settle_cnt);
+		return;
+	}
```

通用路径会写 clock `MISC1=4`、clock `CFG1=0xC0`、`cfg4=0xA5`、`ctrl7=0x02`
（vendor 为 `0x06`）。sdm660-mainline 的工作板用的就是这条路径，且 `ctrl7=0x02`
能出图。**建议顺序**：先做 §2.2 的最小修复（保留 `ctrl7=0x06`），再考虑退回通用路径；
不要一次同时改 ctrl7 和 MISC1，否则无法归因。

### 2.4 判断标准

- 修复后看 `0x728` 是否读回 `0x04`（可在 `csiphy_lanes_enable()` 的 `dev_info`
  里加一行读回，或后续读寄存器）。
- 若 clock lane 恢复后 CSID 开始出现数据中断 / `0x98` 包计数 >0 / VFE 出现 SOF，
  说明 v35 重写的 MISC1 就是直接原因。
- 若仍无数据，保留此修复（它本身是正确的），继续 §1 和 §3。

---

## 3. P1：CSID 4.7 从不编程 `IRQ_MASK`，无法区分“PHY 没给”与“CSID 没解”

### 3.1 事实

- `camss-csid-4-7.c:34-35` 定义了 `CAMSS_CSID_IRQ_MASK(0x068)` 和
  `CAMSS_CSID_IRQ_STATUS(0x06c)`，但整个 4.7/4.1 驱动**没有任何写 0x68 的代码**。
- vendor 的 CSID v3.5 参数表里（`msm_csid_3_5_hwreg.h` 映射结果）：
  ```
  csid_irq_mask_val   = 0x7f010800
  csid_err_lane_overflow_offset_2p = 20
  ```
  vendor 的 debug 路径（`msm_csid.c:130-158`）写：
  ```c
  val = ((1 << lane_cnt) - 1) << 20;       /* lane overflow IRQ */
  val |= 0x7f010800;
  writel(val, base + 0x68);               /* IRQ_MASK  */
  writel(val, base + 0x64);               /* IRQ_CLEAR */
  ```
  4 lane 时 = `0x7ff10800`（包含 reset-done BIT(11) 0x800）。
- 生产版 vendor 也不一定开这个 mask（`DBG_CSID=0`），所以它不是“能出图”的必要条件；
  但排查时没有它，`IRQ_STATUS` 只剩 reset bit，无法判断是 lane overflow、ECC/CRC，
  还是根本没包。当前 `0x800` 很可能只说明 reset 完成。
- 另：TG 路径不会写 `CORE_CTRL_0/1`（`csid_configure_stream()` 的 `tg->enabled`
  分支跳过），所以 **TG 成功并不验证 sensor 路径的 CORE_CTRL_0/1**。这也是下一步
  必须读回/打印的寄存器。

### 3.2 要试的改动（纯诊断，低风险）

文件：`drivers/media/platform/qcom/camss/camss-csid-4-7.c`

1. 顶部加：
   ```c
   #define CAMSS_CSID_IRQ_MASK_VAL	0x7f010800
   ```
2. `csid_configure_stream()` 的 `if (!tg->enabled)` 分支里，写完 `CORE_CTRL_0/1`
   （第 121 行后）加：
   ```c
   val = CAMSS_CSID_IRQ_MASK_VAL |
         (((1 << phy->lane_cnt) - 1) << 20);
   writel_relaxed(val, csid->base + CAMSS_CSID_IRQ_MASK);
   writel_relaxed(val, csid->base + CAMSS_CSID_IRQ_CLEAR_CMD);
   ```
   （TG 路径想开也行，用 `4` 条 lane。）
3. `csid_isr()` 第 184 行的 `dev_dbg` 打开动态调试，或临时改 `dev_info` 并打印
   `IRQ_STATUS` 原始值；
4. 推流 1 秒后额外读取并打印：
   - `0x098` total packets received
   - `0x09c` ECC error count
   - `0x0a0` CRC error count

### 3.3 判断标准

| 观测 | 结论 |
|---|---|
| `0x98` 包计数 > 0，`IRQ_STATUS` 有数据/错误位 | PHY→CSID 已通，问题在 CSID RDI / ISPIF / VFE（下一步查 `CORE_CTRL`/CID） |
| lane overflow 位（20..23）频繁 | PHY 没锁住 / settle / lane 配置问题（回到 §2） |
| `0x98` 始终 0，`IRQ_STATUS` 无任何数据位 | PHY 没有向 CSID 输出，继续查 PHY 电源/时钟/lane（§1、§2） |
| `CORE_CTRL_0` 读回不是 `0x32103` 或 `CORE_CTRL_1` 不是 `0x000f` | sensor 路径 CSID 配置错了（但当前代码算出来应与 vendor 一致） |

---

## 4. P2：几个值得做 A/B 的具体点

### 4.1 `cmn_ctrl7` 的写入时机（vendor 在 lane 之后）

- 当前：`camss-csiphy-3ph-1-0.c:1274-1286` 先写
  ```c
  val = (version == CAMSS_660) ? 0x06 : 0x02;
  writel_relaxed(val, ... CTNLn(offset, 7));   /* 0x81c */
  ...
  csiphy_gen1_config_lanes(...);
  ```
- vendor `msm_csiphy.c:292-300` 是在整个 2-phase lane 配置**之后**才写
  `cmn_ctrl7`（非 combo 写 0x6，combo 写 0x2）。值本身我们已对齐（0x6），
  仅顺序不同。
- 建议 A/B：把 1274-1277 的 `ctrl7` 写移到 `csiphy_gen1_config_lanes()` 调用之后、
  IRQ mask 写入之前。如果模拟前端状态机在 ctrl7 使能时就锁存 lane 配置，这个顺序
  会有影响；若无效，恢复即可。

### 4.2 CSID `csi0` 时钟 200MHz vs 310MHz

- 实测 link = 1488 Mbps/lane → `link_freq=744MHz`；`csid_set_clock_rates()`
  （`camss-csid.c:539-599`）用 `min_rate = link_freq/4` 加 5% margin：
  `744/4*1.05 = 195.3MHz`，表 `{100M,200M,310M,404M,465M}` 选到 **200MHz**。
- 200MHz 在数学上够（裸需求 186MHz，留 7.5% 余量），且 sdm660-mainline 的
  whyred S5K2L7（666MHz link）就是用 200MHz 出图；但 744MHz 比 666MHz 高 12%，
  余量更薄。
- vendor 的 CSID0 时钟是 **310MHz**（`oppo-17011-camera.dtsi:174`，`csi_src_clk`）。
- 建议 A/B：把 `camss.c:896-897` 的 csi0 表临时改为 `{ 310000000 }`（或再加一行
  310M 作为首项）；若 CSID 开始解码而 200MHz 不行，说明是 CSID 带宽边缘。
  先做 §1/§2；只有 PHY 有数据但 CSID 无包时再做这个。

### 4.3 传感器 link_freq 738000000 → 744000000

- MTK 开源 S5K2P7 驱动（`AgentFabulous/begonia` 的
  `s5k2p7mipiraw_Sensor.c:1298-1301`）明确写
  `Preview 2320*1744 30fps 24M MCLK 4lane 1488Mbps/lane` → link_freq = 744MHz；
  PLL 寄存器 `0x030c=4, 0x030e=0x7c` 也对应 744MHz。
- 当前 `s5k2p7.c:417-419` 写 738MHz。对本链路各 bucket 无影响：
  - CSIPHY timer 269.333MHz、settle 仍 17；
  - CSID 仍选 200MHz；
  - VFE pixel_rate 590.4M→595.2M，VFE 时钟仍 120MHz。
- 低优先级：改成 `744000000` 并更新注释即可，不必单独为它开一次机。

### 4.4 传感器 endpoint `data-lanes` 改成 1-based

- `sdm660-oppo-r11s.dts:1262-1265` 传感器 endpoint 写 `<0 1 2 3>`；工作板
  （jasmine/whyred）是 CSIPHY endpoint `<0 1 2 3>`、传感器 endpoint `<1 2 3 4>`。
- 当前 s5k2p7 驱动只检查 `num_data_lanes`，所以无功能影响；改成 `<1 2 3 4>` 更规范。

### 4.5 MCLK `assigned-clocks` 指向源时钟

- `sdm660-oppo-r11s.dts:1247-1250` 用 `CAMSS_MCLK0_CLK`（gate）；工作板用
  `MCLK0_CLK_SRC`。gate 有 `CLK_SET_RATE_PARENT`，理论上等价，但先确认
  `dmesg` 的 `MCLK = ... Hz` 是 24000000，并看 `clk_summary` 中
  `mclk0_clk_src` / `camss_mclk0_clk` 的 rate 与 enable count。
- 如果实际不是 24MHz，sensor PLL 全错（寄存器值读回对也没用），这可以直接解释
  无 MIPI 输出。改法：
  ```diff
  - assigned-clocks = <&mmcc CAMSS_MCLK0_CLK>;
  + assigned-clocks = <&mmcc MCLK0_CLK_SRC>;
    assigned-clock-rates = <24000000>;
  ```
  对应 `include/dt-bindings/clock/qcom,mmcc-sdm660.h:32`。

---

## 5. 已核对、不应再怀疑的项（避免走回头路）

### 5.1 CSIPHY

| 项 | 结论 |
|---|---|
| `lane_cfg` 解析 | `camss_parse_endpoint_node()`（`camss.c:4758-4800`）从 **camss endpoint** 取 `data-lanes=<0 1 2 3>` → `data[i].pos=0..3`；vendor 4-lane 的 block 偏移也是 0x000/0x200/0x400/0x600（`msm_csiphy.c:459-472`）。✅ |
| `lane_mask` / `cmn_ctrl5` | `get_lane_mask` 的 0x8f 只用于 combo 判断；`lanes_enable` 写 `0x80|BIT(2*pos)` = **0xD5**，与 vendor lane_mask=0x1f 算出的 0xD5 一致（`msm_csiphy.c:439-453`）。✅ |
| settle | link 744MHz、timer 269.333MHz → `settle_cnt=17`（`(17+6)*3.713ns≈85.4ns`）；MTK S5K2P7 的 `mipi_data_lp2hs_settle_dc = 85`（`mtk s5k2p7mipiraw_Sensor.c:86-150`）完全吻合。✅ 不是 settle 问题。 |
| timer 时钟 | `csiphy_set_clock_rates()` 的 `strstr("timer")` 正确抓到 `csiphy0_timer`，`timer_clk_rate=269333333`；`csi0_phy=269333333`。✅ |
| timer 表只有 `{269333333}` | 对 744MHz link 选出来的值与 PR #270 的 `{100M,200M,269333333}` 一样都是 269.333；不影响。若想完全对齐 PR，可恢复 3 项表。 |
| vendor D-PHY 值 | 2-phase 路径逐项对齐：CFG7=2、CFG6=1、CFG8=3、CTRL15=0xB8、CFG2=8、CFG3=settle、data CFG1=0xD7、clock 0x700=0xC0/0x70C=0xA5、CFG5=0x52、CFG9=1、TEST_IMP=0xA；**唯一不一致是 clock MISC1**（§2）。 |
| `cmn_ctrl7` 值 | vendor 2-phase 非 combo 写 0x6；当前代码 0x6 ✅（仅顺序问题，§4.1）。 |
| `cmn_ctrl0` | reset 已经 1→0；v35 再写 0 无害 ✅。 |
| IRQ mask 值 | `cmn_ctrl11..21 = FF FF FB FF 7F FF FF EF FF FF FF`，与 vendor 表一致 ✅。 |
| `base_clk_mux` | 当前写 `csid_id=0`（低 4 位），与 vendor 对 csid_core=0 一致；sdm660-mainline 甚至不写这个寄存器也能工作。若 `dev_info` 里 `mux=` 读回 0 则无影响。✅ |
| 时钟路径 | `csi0_phy` 在 sdm630.dtsi 映射到 `CAMSS_CPHY_CSID0_CLK`，其 parent 是 `camss_csiphy0_clk` → `csiphy_clk_src`；enable 子 gate 会带起父链，rate set 也会向上传播。sdm660-mainline 同映射，PR #270 出图。✅ 不是少 `csiphy0` 时钟。 |
| `csiphy_reset` | 写 0x800=1/0，与 vendor `msm_csiphy_3ph_reset` 相同 ✅。 |

### 5.2 CSID

| 项 | 结论 |
|---|---|
| `CORE_CTRL_0` | lane_cnt-1=3，lane_assign=0x3210 → **0x32103**；与 vendor lane_assign=0x4320 经 `{0,4,1,2,3}` 映射后的 0x3210 一致（`msm_csid.c:360-392`）。✅（但 TG 不写它，需读回确认） |
| `CORE_CTRL_1` | `csiphy_id(0)<<17 | 0xf` = **0x000f**；vendor `phy_sel<<17 | 0xF`（`msm_csid.c:399-402`），当前树已对 660 改成 0xf。✅ |
| CID LUT / CFG | `CID_LUT_VC_0` byte0 = RAW10 DT 0x2b；`CID_0_CFG` = `decode_format(0x2)<<4 | 0x3` = 0x23；与 vendor `msm_csid_cid_lut()` 相同（`msm_csid.c:105-122`）。TG 也走这段，已验证。✅ |
| RDI 使能 | `CID_0_CFG` 的 `ISPIF_EN|RDI_EN`=0x3；RDI 无 plain packing（源格式是 1X10，不是 2X8）。✅ |
| 时钟 | csi0 200MHz：见 §4.2；`csi0_pix`/`csi0_rdi`/`cphy_csid0` 都在 clock 表里并被 enable；`camss_csi0_clk` 有 `CLK_SET_RATE_PARENT`，rate 会传到 `csi0_clk_src`。✅ |
| 复位 | `RST_CMD=0x7fff` + 等 IRQ bit11，与 vendor 相同。✅ |
| LUT/CID 地址 | 0x14/0x24/0x64/0x68/0x6c 与 `csid_v3_5` 表逐项一致（脚本映射确认）。✅ |

### 5.3 ISPIF / VFE

- **ISPIF 路由被 TG 实测验证**：`csid0→ispif0→vfe0_rdi0` 能出帧，说明
  `ispif_select_clk_mux(RDI0, csid0, vfe0)`、`ispif_select_csid(RDI0, 0)`、
  `ispif_select_cid(RDI0, cid0)`、`ispif_set_intf_cmd` 对真实数据路径也成立。
  TG 与 sensor 走的是同一个 RDI0/CID0 路由，无需改 ISPIF。
- 可顺手读回确认：`INTF_INPUT_SEL(0) @0x244` bits[5:4]=0；
  `RDI_INTF_0_CID_MASK(0) @0x264` bit0=1；`CSI_RDI_CLK_MUX_SEL @0xca00028` 低 4 位=0；
  `ISPIF_VFE_0_RDI_INTF_0_STATUS @0x2d0` 低 4 位应为 0xf（idle）。
- **VFE RDI0 输出被 TG 实测验证**；`vfe0 reg_update line0 wrote 0x2` 说明命令写入
  正常，没有 SOF 是因为上游没帧，不是 VFE 自身丢弃。无需改 VFE。
- 注意一个非 bug 的差异：TG 时 `camss_get_pixel_clock()` 找不到 sensor，VFE 时钟
  走“最高档” **576MHz**；接上 sensor 后，sensor 上报 pixel_rate=590.4M，RDI0 按
  `pixel_rate*10/64*1.05≈96.9MHz` 选 **120MHz**。120MHz 按驱动公式是够的，但若
  后续出现 VFE 侧异常（overflow/halt），可把 vfe0 时钟强制提高做 A/B；它与
  “完全无 SOF”无关。
- `sdm660_resources` 没有 `.icc_res`（`vfe-mem` 带宽投票缺失），DT 有
  `interconnects`；不影响 SOF/中断，属后续清理项，不是本次根因。

---

## 6. `sdm660-mainline` fork / issue #270 对照

实际仓库：`sdm660-mainline/linux`，当前默认分支 `sdm660-7.3.y`；PR #270
（`m0rf30/qcom-sdm660-7.2.y-camss`）仍 open，7 个 commit / 5 文件。与本地树对照：

| PR #270 内容 | 本地状态 |
|---|---|
| 1. binding 增加 `vdd_sec-supply` | 本地 `csid_res_660` 已用 `vdd_sec`，但 binding 没写；**r11s 板级也没给** → §1 |
| 2. binding 文档化 top GDSC | 已等价完成 |
| 3. sdm630.dtsi `power-domains` 加 `CAMSS_TOP_GDSC` | 已在 r11s 覆盖（`power-domain-names="vfe0","vfe1","top"`）✅ |
| 4. VFE genpd link 引用计数（替代 #264 版） | 本地已是引用计数版（`camss-vfe.c:878-925`）✅ |
| 5. SDM660 分配 ISPIF | 已加（`camss.c:5404-5414`）✅ |
| 6. CSIPHY 时钟率修复 | 已等价实现（`csiphy.c:183-184, 693-699`；`camss.c:832-833`）✅ |
| 7. CSID2/3 → VFE0/1 映射 | 已加（`camss.c:4693-4748`）✅ |

fork 的工作板上还做了本地树**没做**的事：

1. **`vdda-supply` + `vdd_sec-supply` 挂到 `&camss`**（PR #264/#267 都加）——§1。
2. 用通用 `csiphy_gen1_config_lanes()`，**没有**本地 `_v35` 重写——§2。
3. 传感器 endpoint `data-lanes=<1 2 3 4>`、CSIPHY endpoint `<0 1 2 3>`；sensor 驱动
   使用 `assigned-clocks = <&mmcc MCLK0_CLK_SRC>`——§4.4/4.5。
4. 没有额外的 SDM660 CSIPHY 初始化 / GDSC 之外的 quirk。

> 结论：fork 的 SDM660 相机能工作，靠的是“ISPIF+top GDSC+时钟率”+ 通用 CSIPHY
> gen1 路径 + 正确的 `&camss` 电源。本地树把前三项都补了，但漏了电源，并且把
> CSIPHY lane 配置换成了会破坏 clock lane MISC1 的 v35 重写。

---

## 7. 建议的验证顺序（一次开机做一层）

1. **只做 §1（DTS 加 `vdda`/`vdd_sec`）**，重新编译 DTB/内核。
   - `dmesg` 检查不再有 dummy regulator 警告；
   - 看 CSIPHY IRQ / CSID status / VFE SOF。
   - 若直接出帧：根因 = 缺模拟电源；v35 的 MISC1 可能因为其他条件没暴露，仍建议修。
2. **做 §2.2（clock lane MISC1=4）**。
   - 若此时出帧：v35 重写的 MISC1 是直接原因；
   - 若仍无：保留修正。
3. **做 §3（CSID IRQ mask + 0x98/0x9c/0xa0 统计）**，一次推流就能分辨：
   - PHY→CSID 有没有包、有没有 lane overflow；
   - 同时读回 `CORE_CTRL_0/1`（0x004/0x008）、`CID_LUT_VC0`（0x014）、
     `CID_0_CFG`（0x024），期望 `0x32103 / 0x000f / 0x0000002b / 0x00000023`。
4. 若 PHY 有包、CSID 无 RDI：再查 §4.2（310MHz）和 CSID `CORE_CTRL`。
5. 若 CSID 完全无包但仍无 lane：做 §4.1（ctrl7 顺序）或 §2.3（退回通用 gen1），
   并核对 MCLK/寄存器读回（§4.5、§8）。

### 寄存器读回清单（推流 1 秒后）

| 模块 | 地址 | 期望 | 说明 |
|---|---|---|---|
| CSIPHY | 0x728 | 0x00000004 | clock lane MISC1（当前 v35 会读 0） |
| CSIPHY | 0x700 | 0x000000c0 | clock CFG1 |
| CSIPHY | 0x70c | 0x000000a5 | clock CFG4 |
| CSIPHY | 0x028/0x228/0x428/0x628 | 0 | data MISC1 |
| CSIPHY | 0x814 | 0x000000d5 | cmn_ctrl5（4 lane+clk） |
| CSIPHY | 0x818 / 0x81c | 1 / 6 | cmn_ctrl6 / ctrl7 |
| CSIPHY | 0x8b0..0x8d8 | 出错时非 0 | 11 个 status |
| CSID | 0x004 / 0x008 | 0x00032103 / 0x0000000f | CORE_CTRL_0/1 |
| CSID | 0x014 / 0x024 | 0x0000002b / 0x00000023 | LUT_VC0 / CID_0_CFG |
| CSID | 0x068 / 0x06c | 0x7ff10800 / 数据位 | IRQ mask/status（加 §3 后） |
| CSID | 0x098/0x09c/0x0a0 | >0 / 0 / 0 | 收包/ECC/CRC |
| ISPIF | 0x244 / 0x264 | bits5:4=0 / bit0=1 | input sel / RDI0 CID mask |
| ISPIF | 0xca00028 | low4=0 | RDI clk mux（VFE0←CSID0） |
| ISPIF | 0x2d0 | low4=0xf | RDI0 intf idle |

---

## 8. 传感器侧顺带核对（超出 camss 主线，但能快速排除）

- **MCLK**：`dmesg | grep "MCLK ="` 应为 `24000000 Hz`；
  `clk_summary` 中 `mclk0_clk_src` 24MHz、`camss_mclk0_clk` enabled。不是 24MHz
  时 sensor PLL（`0x0306=0x69` 等）输出不对，MIPI 不会有正确时钟；见 §4.5。
- **link 速率**：MTK 源确认 `1488Mbps/lane` = 744MHz；当前 738MHz 只是略低，
  不会导致“完全无输出”。
- **0x300a**：MTK preview 表写 0（`mtk s5k2p7mipiraw_Sensor.c:1283`），capture 表
  写 1；当前驱动用的 MTK preview 表写 0，与 MTK preview 一致，不是问题。
- **0x0b0e=1 / 0x6214=0x7970 / 0x0100=1**：与 MTK `preview_setting()` +
  `streaming_control()` 的顺序一致（`mtk ...:436-446, 1298-1317`）。
- 传感器 DTS 电源/GPIO（VANA gpio50、VDIG pm660l gpio4、RESET gpio48、VAF gpio1）
  与 vendor camera@0 一致；I2C 能读写说明 reset/MCLK 基本正常，但电源仍然影响
  模拟 MIPI 输出（尤其 VANA/VDIG 若只靠 load switch 而未真正上电，I2C 仍可能应答）。
  可测：推流时量 VANA/VDIG 电压、MCLK 波形；若 MCLK 与电源都正常，问题就落在
  CAMSS 侧（§1/§2）。

---

## 9. 一句话

**最可能的两处根因是：**
1. r11s 的 `&camss` 没给 `vdda`/`vdd_sec`，MIPI CSI 模拟电源未上电（CSID 拿到 dummy
   regulator，TG 不走模拟前端所以正常）；
2. 本地 v35 重写把 clock lane `MISC1(0x728)` 写成 0 而不是 4，D-PHY clock lane
   不被识别。

先补电源、再把 MISC1 改回 4；若仍无包，再开 CSID IRQ mask 看 0x98/0x9c/0xa0 与
CORE_CTRL 读回。其余路径（settle、lane_mask、CORE_CTRL_0/1、CID/LUT、ISPIF、VFE）
经源码对照与 TG 实测均无问题。
