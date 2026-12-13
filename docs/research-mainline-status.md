# 主线 camss 在 SDM660 上的现状调研

日期：2026-12-13
范围：只读调研（web + 本地源码核对），未修改任何代码。
关联文档：[docs/camera.md](camera.md)（我们的 IMX398 进展与寄存器证据）。

---

## 0. 结论速览

**判定：部分可用（partially working），已有先例但不在上游、不在任何发行版里；OPPO R11s 没有任何公开先例。**

| 问题 | 结论 | 置信度 |
| --- | --- | --- |
| 有没有人在 mainline camss 上把 SDM660 相机跑通？ | **有**。Xiaomi Mi A2 / Redmi Note 6 Pro 上已出图（yavta raw 30fps、libcamera 出 PPM），但用的是 `sdm660-mainline` fork 的 7 个 camss 补丁，不是原生 7.2.x | 高（多个 PR 交叉验证 + 出图截图） |
| 原生 mainline（含我们的 7.2.3）能采吗？ | **没有公开成功记录**。pmOS/Nura 设备页 jasmine/whyred 的 Camera 记为 Broken，SoC 页记为 Partial | 中高（wiki + 补丁邮件均无原生成功报告） |
| 我们的 7.2.3 是不是被改坏了？ | **不是**。`camss-vfe-4-8.c`、`camss-video.c` 与 master 逐字节相同，`camss-3ph` 只多了一行我们自己的 debug | 高（已 diff） |
| ISPIF 是 RDI 通路的必需品吗？ | **没有证据证明必需，但也没有"不带 ISPIF 的 sdm660 出图"先例**；且 mainline 是"意外"丢掉 660 的 ISPIF 的，DT 里 ispif 资源一直都在 | 见 §3 |
| 最可能的 no-SOF 原因 | **ISPIF 缺失 ⇒ `csi_clk_mux`（0x0ca00028）从没被写过**，而它是 CSID→VFE 时钟通路的选通开关（假设，需实测） | 推断 |

三条最有价值的线索：

1. **ISPIF 被上游意外丢掉**：`9d95baf9fc "media: camss: Make ISPIF subdevice optional"`（2021-03，为 SM8250/Titan 而做）把 ISPIF 从内嵌结构体改成按版本分配指针，只给 `CAMSS_8x16/8x96`，**SDM660 从此不再有 ISPIF**（v5.11/v5.12 是有的）。而所有已知能出图的 sdm660 配置都把 ISPIF 打开。
2. **`csi_clk_mux` 没人写**：唯一写这个寄存器的是 `camss-ispif.c` 的 `ispif_select_clk_mux()`。ISPIF 不实例化 ⇒ 660 上 `0x0ca00028`（CSI RDI clk mux）永远是默认值。
3. **CSIPHY 时钟率选择 bug**：`timer_clk_rate` 会被 `csiX_phy` 的 rate 覆盖，settle 算错——我们观测到的 settle 11 vs vendor 17 正是它；上游正确修法是 `strstr("timer")` 守卫 + 把 `csiX_phy` 固定为 269.333 MHz（不是我们那种改 rate 表）。

⚠️ 打开 ISPIF 前必读：7.2.3 的 `vfe_pm_domain_off()` 在 ISPIF 存在时会 `device_link_del(NULL)` 崩溃，必须同时打 genpd 引用计数补丁（见 §4 补丁 4）。

---

## 1. 上游 camss 对 SDM660 支持的完整时间线

| 时间 | 事件 | 链接 |
| --- | --- | --- |
| 2020-10 | AngeloGioacchino Del Regno 发 v2「Add support for SDM630/660 Camera Subsystem」（7 补丁：ISPIF 按 VFE ID 复位、VFE 4.7 函数改名、VFE 4.8 支持、CAMSS 660 资源、CSIPHY 3ph 660、DT binding、csiphy csiX_phy 设速率）。**在 Sony Xperia XA2（SDM630）上测试，VFE0/1 只跑 RDI** | [lore 线程](https://lore.kernel.org/linux-arm-msm/20201030154305.GA3896512@bogus/T/) |
| 2020-12-29 | 合入 `qcom/linux for-next`，进入 **v5.11**。commit：`864ed874d74a`(ispif reset)、`1786653aa2e3`、`40296e712cad`(VFE4.8)、`9e5d158189c6`(SDM630/636/660)、`e486781b74cc`(csiphy-3ph)、`3cba9d22c358`(bindings)、`4863b93cfd2d`(csiphy rate) | 同上的 patchwork-bot 回信 |
| 2021-03-16 | **`9d95baf9fc` "media: camss: Make ISPIF subdevice optional"**（Robert Foss）。动机是 Titan/SM8250 没有 ISPIF；实现上把内嵌 `struct ispif_device ispif` 改成指针，只给 8x16/8x96 分配 → **CAMSS_660 静默失去 ISPIF（v5.13 起）** | [commit](https://github.com/torvalds/linux/commit/9d95baf9fcf8) |
| 2025-06-12 | Bryan O'Donoghue「Fix two bugs in mainline」：① `csiphy-3ph` 误删 SDM660/SDM670 的 gen1 PHY 初始化（**这期间 SDM630/660 连 probe 都不过**）；② vfe 注册时序竞态 | [openwall](https://lists.openwall.net/linux-kernel/2025/06/12/429) |
| 2025-12 ~ 2026-04 | 7.3/7.4 周期一批 CSID/VFE 修复（"Fix RDI streaming for CSID GEN2/340/680/GEN3" 等）。注意：**都是 CSID GEN2/340/680/GEN3 代，不覆盖 sdm660 用的 `csid_ops_4_7`** | [7.2 分支 camss 提交列表](https://github.com/sdm660-mainline/linux/commits/qcom-sdm660-7.2.y/drivers/media/platform/qcom/camss) |
| 2026-11-22 | Bryan O'Donoghue「Two routing fixes and one tidy-up」，其中 **patch 2「Fix CSID to VFE routing for non ISPIF platforms」**：非 ISPIF 平台必须 1:1（CSID0→VFE0…），当前多对多映射是错的；并新增 `csid_num != vfe_num → -EINVAL` | [cover](https://lore.kernel.org/all/20261122-camss-routing-fixes-v1-0-0deeeaca2622@kernel.org/) / [patch 2](https://lore.kernel.org/all/20261122-camss-routing-fixes-v1-2-0deeeaca2622@kernel.org/)，Loic Poulain 已 RB |
| 2026-11-23 / 12-02 | Gianluca Boiano（M0Rf30）上游发「Sony IMX376 on SDM660 using the MIPI CCS driver」v1/v2。**在 Mi A2（SDM660）上实测出图**：2592x1940 36fps、5184x3880 29fps。camss 侧只需 2 个通用修复（不 stream 传感器上游子设备、link freq 取绑定子设备） | [v1 patchew](https://patchew.org/linux/20261123-b4-ccs-imx376-v1-0-2b26850a6f11@gmail.com/) / [v2 patchew](https://patchew.org/linux/cover.1796251498.git.morf3089@gmail.com/) |

> 注：v2 系列目前在 lore/patchew 上**没有维护者回复**，未合入。

---

## 2. 上游 CAMSS_660 现在到底实现了什么

以我们本地 7.2.3 源码为准（`src/drivers/media/platform/qcom/camss/`），关键点：

- **资源表齐全**：`sdm660_resources`（`camss.c:5616`）有 csiphy×3、csid×4、vfe×2、**`.ispif_res = &ispif_res_660`**。
- **ops 分配**：csid 用 `csid_ops_4_7`、vfe 用 `vfe_ops_4_8`、csiphy 用 `csiphy_ops_3ph_1_0`。硬件版本寄存器实际读到 CSID 5.0.0 / VFE 8.0.3，这是版本寄存器编码，不代表 ops 选错（Mi A2 同 SoC 同 ops 能出图）。
- **CSID=4 但 VFE=2**：`csid_res_660` 4 个、`vfe_res_660` 2 个。
- **ISPIF 有资源、有代码、但永不实例化**：
  - `camss.c:5388-5396` 的分配门只包含 `CAMSS_8x16/8x39/8x53/8x96`，**不含 CAMSS_660**；
  - `camss-ispif.c:1107` `if (!camss->ispif) return 0;` → 直接跳过；
  - 但 `camss-ispif.c:1113-1122` 仍保留 `CAMSS_660 → line_num = 4`、`ispif_formats_8x96` 的活代码（**死代码**）。
- **DT 其实已经把 ISPIF 描述好了**：`arch/arm64/boot/dts/qcom/sdm630.dtsi` 的 `camss@ca00020` 节点里 `reg-names` 含 `"ispif"`（`0x0ca31000, 0x500`）、`interrupt-names` 含 `"ispif"`（`GIC_SPI 309`）、`clock-names` 含 `"ispif_ahb"`。
  → **不需要改 DT**；我们的 [docs/camera.md](camera.md) §4 第 4 条「sdm660.dtsi 里根本没有 ispif 节点」这个判断是错的（camss 的 ISPIF 不是子节点，是 camss 节点里的 reg/irq/clock 条目，已经在）。
- **CSID↔VFE 链接目前是多对多**（`camss.c:4995` 起的 else 分支，4 CSID × 2 VFE × 每个 VFE 的 line 数），这正是 Bryan 2026-11 要修的（非 ISPIF 平台应为 1:1）。

### 2.1 一个重要的自相矛盾

Bryan 的路由补丁（待合入）给非 ISPIF 平台加了：

```c
if (camss->res->csid_num != camss->res->vfe_num)
        return dev_err_probe(camss->dev, -EINVAL,
                             "csid_num %u != vfe_num %u\n", ...);
```

SDM660 正是 4 CSID / 2 VFE ⇒ **打上这个补丁后，不带 ISPIF 的 sdm660 会 probe 直接失败**。
也就是说上游自己"非 ISPIF 平台 = 1:1 CSID↔VFE"的模型和 sdm660 的 4:2 拓扑是矛盾的；要让 sdm660 符合上游模型，只能走 ISPIF 分支（ISPIF 平台允许任意 CSID→任意 VFE）。这是"660 应当按 ISPIF 平台对待"的一个间接上游论据。

---

## 3. ISPIF 对 RDI 通路到底是不是必需的（证据汇总）

先说结论：**没有证据表明 csid0→vfe0 的 RDI0 必须经过 ISPIF；但公开世界里没有一例"不带 ISPIF 的 sdm660 出图"，而所有已知能出图的配置都带着 ISPIF。**

| # | 证据 | 方向 | 来源 |
| --- | --- | --- | --- |
| 1 | v5.11/v5.12：`struct ispif_device ispif` 是内嵌结构体，`ispif_res_660` 存在 ⇒ SDM660 **有** ISPIF 子设备，line_num=4 | 原本设计有 | v5.12 `camss.h` 已核对 |
| 2 | v5.13 起 ISPIF 变可选，只给 8x16/8x96 ⇒ 660 丢掉；commit 动机写的是 "ISPIF is an IP-block that is only present in the CAMSS generation…"（为 Titan 而改），**没有一句说 660 不需要** | 更像误伤 | [9d95baf9fc](https://github.com/torvalds/linux/commit/9d95baf9fcf8) |
| 3 | `sdm660_resources.ispif_res = &ispif_res_660` 至今保留在 master（死代码），`msm_ispif_subdev_init()` 至今保留 660 分支 | 上游仍预期 660 有 ISPIF | master `camss.c:5670`、`camss-ispif.c:1120` |
| 4 | sdm660-mainline `ce30e60c06 "Allocate ISPIF on SDM660"`：把它补回来，且其 jasmine/tulip/whyred 全部出图配置都含它 | 工作配置有 | [commit](https://github.com/sdm660-mainline/linux/commit/ce30e60c06) |
| 5 | 硬件直连证据（`4ecc3adc4a`）："CSID2 and CSID3 are statically wired to VFE0 and VFE1 in the hardware" ⇒ 说明 sdm660 的 CSID→VFE 是静态直连的，CSID0→VFE0 天然成立 | 直连物理上可行 | [commit](https://github.com/sdm660-mainline/linux/commit/4ecc3adc4a) |
| 6 | 上游把 660 当作"非 ISPIF 平台"来写路由补丁（1:1 CSID0→VFE0） | 直连是上游模型 | §2.1 |
| 7 | **`csi_clk_mux` 只有 ISPIF 驱动会写**：`ispif_select_clk_mux()`（`camss-ispif.c:422`）写 `0xca00020`(PIX mux) / `0xca00028`(RDI mux)，RDI 的位域是 `bit (vfe*12)`，值 = csid id。ISPIF 不实例化 ⇒ 这两个寄存器在 660 上**永远是默认值、无人初始化** | ISPIF 至少补上一个必需初始化 | 本地源码核对 |
| 8 | 我们的 CSID testgen 也不出帧（[camera.md](camera.md) §4）——testgen 与 sensor/PHY 无关，只走 CSID→VFE。这指向"CSID 输出到 VFE 的通路不通"，与 #7 的时钟 mux 假设一致 | 支持 #7 | 我们自己的实测 |

**可检验的推论（建议第一件事就做）**：ISPIF 使能时，`ispif_select_clk_mux(RDI0, csid=0, vfe=0, 1)` 会把 `0x0ca00028` 的 bit[3:0] 写 0。如果上电/reset 默认值不是 0（或该 mux 未选通任何 CSI 源），VFE 就永远收不到 CSI 数据 → 没有 SOF、没有 reg_update —— 与我们观察到的"VFE 只收到 RESET_ACK 和 BUS_BDG_HALT_ACK"完全吻合。

---

## 4. 可以直接借鉴/移植的补丁清单

### 4.1 sdm660-mainline fork 的 camss 修复集（issue #270，2026-11，**尚未上游**）

来源：[sdm660-mainline/linux#270](https://github.com/sdm660-mainline/linux/issues/270)「media: qcom: camss: SDM660 fixes (TOP GDSC, ISPIF, CSIPHY rate, CSID mapping)」。7 个补丁，其中 5 个动 camss/DTS：

| # | 补丁 | 作用 | 与我们的关系 | 风险 |
| --- | --- | --- | --- | --- |
| 1 | dt-bindings: qcom,sdm660-camss: add vdd_sec supply | 补 binding 的 `vdd_sec` | 我们 `csid_res_660` 里已有 `vdda`/`vdd_sec` 两个 supply，需确认板级 DT 给没给 | 低 |
| 2 | dt-bindings: document CAMSS top GDSC | 文档 | 无关 | — |
| 3 | arm64: dts: qcom: sdm630: add CAMSS TOP GDSC | `power-domains` 加 `<&mmcc CAMSS_TOP_GDSC>` | **我们已在 `dts/sdm660-oppo-r11s.dts:197` 做了等价修改**（含 `power-domain-names = "vfe0","vfe1","top"`） | 已采用 |
| 4 | camss: don't share the VFE device link with ISPIF reset（`3003e7d2be`） | `vfe_pm_domain_on/off` 改成引用计数，修 `device_link_del(NULL)` oops | **必须与 #5 同时打**，否则我们 7.2.3 会在 ISPIF 复位时崩（本地 `camss-vfe.c:878-905` 正是被修的有 bug 版本） | 必带 |
| 5 | camss: Allocate ISPIF on SDM660（`ce30e60c06`） | 分配门加 `CAMSS_660`（+2 行） | **头号候选**，见 §3 | 需 #4 |
| 6 | camss: Fix CSIPHY clock rate selection on SDM660（`59f5191af4`） | `timer_clk_rate` 只从 `*timer*` 时钟取；每个时钟按自己的 round_rate 设置；`csiX_phy` rate 表填 `{269333333}` | **正解**，比我们改 rate 表的做法正确；对应 settle 11→17 | 低 |
| 7 | camss: Map CSID2 and CSID3 to available VFEs on SDM660（`4ecc3adc4a`） | `vfe_parent_dev_ops_get/put` 里 `id % vfe_num` | 我们用 csid0，**非必需** | 低 |

补丁链接：[3003e7d2be](https://github.com/sdm660-mainline/linux/commit/3003e7d2be) · [ce30e60c06](https://github.com/sdm660-mainline/linux/commit/ce30e60c06) · [59f5191af4](https://github.com/sdm660-mainline/linux/commit/59f5191af4) · [4ecc3adc4a](https://github.com/sdm660-mainline/linux/commit/4ecc3adc4a) · [d8ef4530c4](https://github.com/sdm660-mainline/linux/commit/d8ef4530c4)

测试结果（issue #270 原文）：jasmine（Mi A2）IMX376×2 + IMX486 单独及任意两路同时，**29.7–29.9 fps**；tulip（Redmi Note 6 Pro）S5K2L7/OV02A10/S5K3T1 同样出图，`yavta` raw 采集、dmesg 干净。whyred 的相机 PR 见 [#264](https://github.com/sdm660-mainline/linux/pull/264)（17 commits，含 S5K2L7/OV13855/S5K5E8 驱动与 DT），jasmine 见 [#267](https://github.com/sdm660-mainline/linux/issues/267)。

> 该套补丁截至 2026-11-22 的状态是「I will start sending upstream」；我在 linuxtv patchwork 用 `ISPIF SDM660`、`CSID2 CSID3 VFEs` 检索均为 0 条 ⇒ **尚未提交上游**。

### 4.2 上游已合入、且与我们相关的修复（应确认已在树内）

| 补丁 | 说明 | 我们 7.2.3 状态 |
| --- | --- | --- |
| `csiphy-3ph: Fix inadvertent dropping of SDM660/SDM670 phy init`（2025-06，[patchwork](https://patchwork.linuxtv.org/project/linux-media/patch/20250612-linux-next-25-05-30-daily-reviews-v1-1-88ba033a9a03@linaro.org/)） | 修 SDM630/660 无法 probe | **已有**：`csiphy_is_gen2()` 不含 CAMSS_660，走 gen1 路径 |
| `vfe: Fix registration sequencing bug`（同上系列） | 枚举/访问竞态 | **已有**（`camss-vfe-4-8.c` 与 master 逐字节相同） |
| 2020 系列全部 7 个（v5.11） | 660 基础支持 | **已有** |
| 2022「dt-bindings: qcom,sdm660-camss: document interconnects」 | `vfe-mem` icc 路径 | 已有（`icc_res` 在 660 资源里没有？需确认 `sdm660_resources` 无 `.icc_res`——我们的 660 未配 vfe-mem icc，见 §6 待办） |

### 4.3 上游待合入、值得订阅

- **「media: qcom: camss: Fix CSID to VFE routing for non ISPIF platforms」**（2026-11-22，Bryan O'Donoghue，Loic Poulain RB）— [lore](https://lore.kernel.org/all/20261122-camss-routing-fixes-v1-2-0deeeaca2622@kernel.org/)。它不会直接修我们的 no-SOF，但它决定了 sdm660 未来在上游是"非 ISPIF 1:1"还是"ISPIF 平台"，进而决定我们该往哪个方向提补丁。

---

## 5. 我们的树 vs 已知工作配置：差什么

### 5.1 已经有的（不用再折腾）

- **CAMSS TOP GDSC**：`dts/sdm660-oppo-r11s.dts:197` 已加 `<&mmcc CAMSS_TOP_GDSC>` 与 `power-domain-names`（注释也写清了缺它会让 `camss_top_ahb_clk` enable 报 stuck）。
- **2025 csiphy 修复**、**VFE 4.8 / video 主逻辑**：与 master 一致。
- `camss-3ph` 只多了一行我们自己的 `dev_info` 调试（`csiphy_lanes_enable()` 末尾）；`camss-csiphy.c`、`camss-csid.c` 与 master 的 diff 是**版本 API 差异**（`devm_kcalloc` vs `devm_kzalloc_objs`，7.2.3 早于 master 的 PHY 子设备重构），不是我们的改动。
- CSIPHY settle 值已按 vendor 目标调到 17（通过改 rate 表达成）。

### 5.2 还缺的（按优先级）

1. **ISPIF 分配**（`ce30e60c06`，2 行）+ **genpd 引用计数**（`3003e7d2be`，必须同打）。DT 无需改动，`sdm630.dtsi` 已经有 `ispif` reg/irq/clock。
2. **CSIPHY 时钟率的正解**（`59f5191af4`）：`csiphy_set_clock_rates()`（`camss-csiphy.c:137`）里 `csiphy->timer_clk_rate = round_rate;` 会被后面 `csi0_phy` 的 rate 覆盖；正确做法是只让名字含 `timer` 的时钟写 `timer_clk_rate`、每个时钟按自己的 `round_rate` 设置，并把 `csiX_phy` 的 rate 表填 `{269333333}`（`camss.c:832-874` ）。这比我们"把 3 份 rate 表都改成 269333333"的做法更贴近上游意图，也解释了我们看到的 settle 11 vs 17。
3. **vdd_sec 电源**（binding 补丁 1）：确认 `&camss` / 板级是否提供了 CSID 的 `vdda`/`vdd_sec`；`csid_res_660` 的 regulators 是 `vdda` + `vdd_sec` 两路。
4. （可选）**CSID2/3 → VFE0/1 映射**（`4ecc3adc4a`）——我们用 csid0，不影响，但若将来接副摄/前摄需要。
5. （待确认）**vfe-mem icc 路径**：`sdm660_resources` 没有 `.icc_res`/`icc_path_num`（对比 qcm2290/sm8250 都有）。2022 年有 binding 补丁文档化 sdm660 的 `interconnects`（DT 里有 `<&mnoc 5 &bimc 5>` + `vfe-mem`），但资源表没配 → VFE 带宽投票可能缺失。这条**只影响写出帧（bus）**，不影响 SOF 中断，先记为待查。

---

## 6. 建议的下一步（按性价比排序）

1. **零风险先量一下寄存器**（10 分钟）：
   - 读 `0x0ca00028`（CSI RDI clk mux）与 `0x0ca00020`（PIX mux），在 `s_stream` 前后各读一次；
   - 对照 vendor 内核同时刻的值（vendor 的 ispif 会写它）。若默认值 ≠ 0 或与我们期望的 "(csid<<(vfe*12))" 不符 → 基本可锁定 §3 #7 假设。
2. **打开 ISPIF**（补丁 4 + 5，再带 6），然后 media-ctl 接 `csiphy0 → csid0 → msm_ispifN → vfe0_rdi0`：
   - 注意图会变：ISPIF 在时走 `csid→ispif→vfe` 分支；`line->interface` 由"ispif 源 pad 连到哪个 VFE line"在 link 使能时通过 `ispif_link_setup()` 推导（连 `vfe0_rdi0` ⇒ `RDI0`、`vfe_id=0`、`csid_id` 取自 sink 侧 `csid0`），所以链路照常接即可。
   - 必须同时打 `3003e7d2be`，否则 `ispif_reset()` 取 VFE pd 引用后再 `vfe_pm_domain_off()` 会 `device_link_del(NULL)`。
   - 已知遗留坑：`ispif_reset(ispif, line->vfe_id)` 用的 `line->vfe_id` 只在 link 使能后才赋值（2022 年 Vladimir Zapolskiy 在 2020 系列里就指出过 "line->vfe_id is never set"，见 [lore](https://lore.kernel.org/linux-arm-msm/20201030154305.GA3896512@bogus/T/) 的后续回复）；单摄场景一般是 0，问题不大，但要留意。
3. **换成上游的 CSIPHY rate 修法**（`59f5191af4`），确认 `timer_clk_rate` 读回 269333333、settle=17。
4. **重做 CSID testgen 测试**：打开 ISPIF 后再跑一次 test_pattern；如果 testgen 通了，说明通路打通，再回去调 sensor/PHY。
5. **直接问人**：issue #270 的 M0Rf30（= Gianluca Boiano，即上游 CCS 系列作者）与 glavakartela 已经在这条路上踩完了；他们手上有 jasmine（单摄 IMX376）/tulip/whyred 三套配置。问一句"sdm660 单摄 csid0→vfe0 RDI 在不开 ISPIF 的情况下有没有出过图"就能定性 §3 的结论。频道：Matrix `#sdm660-mainline:matrix.org`。

---

## 7. 明确"未证实"的部分（别当结论用）

- **OPPO R11s / CPH17011 没有任何公开的 mainline 相机记录。** 同厂 OPPO R11/T（CPH1707, SDM660）在 sdm660-mainline 有初始 bring-up（[issue #207](https://github.com/sdm660-mainline/linux/issues/207)，已合并又因 review 关闭改拆分），但只到"camera flash LED"，**没有传感器/采集**。
- 我们的 IMX398（CCI1、7bit 0x54、chip id 0xb9）不在任何上游驱动里，也没有 CCS static data；Boiano 的 CCS 方案**不适用**（IMX376/IMX486 是 CCS 兼容的，IMX398 大概率不是）。
- Boiano 上游 CCS 系列（§1 最后一行）虽然 base-commit 是 mainline，但他的 Mi A2 测试用的 DT 来自 sdm660-mainline 的 [#267](https://github.com/sdm660-mainline/linux/issues/267)，而 #267 明确写「Depends on #270」⇒ **那次出图大概率也是带 ISPIF 的配置**。邮件里没有明说，这条属于推断；也正因如此，§3 的"没有一例不带 ISPIF 出图"仍然成立。
- 「ISPIF 缺失 = no-SOF 根因」目前是**推断**，不是证实；CSID testgen 失败同时也可以由 CSID 侧时钟/PHY 引起。§6 第 1 步就是为了把这条假设变成事实。
- 我们没拿到 vendor 内核 ISPIF 的完整寄存器序列。若要做逐位对照，可从 `arter97/android_kernel_xiaomi_sdm660`（或任意 sdm660 vendor 树）的 `drivers/media/platform/msm/camera_v2/ispif/` 取。
- 上游没有任何针对 sdm660 的 CSID/VFE "no SOF" bug 报告；`VFE sof timeout` / `VFE reg update timeout` 这对报错在 msm8996（DB820c）上也被报告过，属于"VFE 收不到 CSI 数据"的通用下游症状，不是 660 特有（[96boards 线程](https://discuss.96boards.org/t/how-to-set-up-device-tree-for-second-camera-on-db820c/5320/2)）。

---

## 8. 发行版/社区现状（回答"pmOS 设备页怎么说"）

| 设备 | 页面 | Camera | 内核 |
| --- | --- | --- | --- |
| Xiaomi Mi A2（jasmine_sprout，SDM660） | [wiki.nura.eco](https://wiki.nura.eco/wiki/Xiaomi_Mi_A2_(xiaomi-jasmine_sprout)) | **Broken** | `linux-postmarketos-qcom-sdm660` **7.2.15-2** |
| Xiaomi Redmi Note 5 Pro（whyred，SDM636） | [wiki.nura.eco](https://wiki.nura.eco/wiki/Xiaomi_Redmi_Note_5_Pro_(xiaomi-whyred)) | **Broken**（Camera Flash 也 Broken） | 同上 |
| SDM660/630/636 SoC 页 | [wiki.nura.eco](https://wiki.nura.eco/wiki/Qualcomm_Snapdragon_660_(SDM660)) | **Partial** | 同上 |

关键点：这些设备共用一个内核包 `linux-postmarketos-qcom-sdm660`，我核对了它的 [APKBUILD](https://gitlab.nura.eco/nura/pmaports/-/tree/main/device/testing/linux-postmarketos-qcom-sdm660)：`pkgver=7.2.15`，`source=` 只有内核 tar 包 + config，**没有任何 camss/相机补丁**。也就是说：**pmOS 用户跑的就是原生 mainline，拿不到 §4.1 的任何修复**；SoC 页的 "Partial" 反映的是社区已知有人在做（#270 那批人），不是发行版已支持。

> 顺带：`linux-postmarketos-qcom-sdm660` 的 config 里 `CONFIG_VIDEO_CAMERA_SENSOR=y`、`CONFIG_MEDIA_CAMERA_SUPPORT=y`，且有 "enable libcamera opts (MR 5391)" 的提交——说明社区在往这个方向铺路，但截至今天还没合入 camss 修复。

---

## 9. 链接汇总（全部为实际抓取过的页面）

**上游邮件/补丁**
1. 2020 v2 SDM630/660 系列（含全部 diff 与 review）— https://lore.kernel.org/linux-arm-msm/20201030154305.GA3896512@bogus/T/
2. 2025-06 两个 mainline 修复 — https://lists.openwall.net/linux-kernel/2025/06/12/429
3. 2026-11 路由修复 cover — https://lore.kernel.org/all/20261122-camss-routing-fixes-v1-0-0deeeaca2622@kernel.org/
4. 2026-11 路由修复 patch 2 — https://lore.kernel.org/all/20261122-camss-routing-fixes-v1-2-0deeeaca2622@kernel.org/
5. Loic Poulain RB 回复 — https://lore.kernel.org/all/CAFEp6-3XFf83bT_uuYEvu4KVin2ZmS4N=B8EsJoJ9HP7ZDkCmg@mail.gmail.com/
6. Boiano CCS/IMX376 v1 — https://patchew.org/linux/20261123-b4-ccs-imx376-v1-0-2b26850a6f11@gmail.com/
7. Boiano CCS/IMX376 v2 — https://patchew.org/linux/cover.1796251498.git.morf3089@gmail.com/
8. patchwork 系列 34504（routing fixes）— https://patchwork.linuxtv.org/project/linux-media/series/34504/

**关键 commit**
9. `9d95baf9fc` Make ISPIF subdevice optional — https://github.com/torvalds/linux/commit/9d95baf9fcf8

**sdm660-mainline fork**
10. issue #270 camss 修复集 — https://github.com/sdm660-mainline/linux/issues/270
11. commit `ce30e60c06` Allocate ISPIF on SDM660 — https://github.com/sdm660-mainline/linux/commit/ce30e60c06
12. commit `59f5191af4` CSIPHY clock rate — https://github.com/sdm660-mainline/linux/commit/59f5191af4
13. commit `4ecc3adc4a` CSID2/3 → VFE — https://github.com/sdm660-mainline/linux/commit/4ecc3adc4a
14. commit `3003e7d2be` VFE genpd link refcount — https://github.com/sdm660-mainline/linux/commit/3003e7d2be
15. commit `d8ef4530c4` CAMSS TOP GDSC — https://github.com/sdm660-mainline/linux/commit/d8ef4530c4
16. PR #264 whyred 相机 — https://github.com/sdm660-mainline/linux/pull/264
17. issue #267 jasmine 相机 — https://github.com/sdm660-mainline/linux/issues/267
18. issue #207 OPPO R11/T bring-up — https://github.com/sdm660-mainline/linux/issues/207

**发行版/wiki**
19. Mi A2 设备页 — https://wiki.nura.eco/wiki/Xiaomi_Mi_A2_(xiaomi-jasmine_sprout)
20. whyred 设备页 — https://wiki.nura.eco/wiki/Xiaomi_Redmi_Note_5_Pro_(xiaomi-whyred)
21. SDM660 SoC 页 — https://wiki.nura.eco/wiki/Qualcomm_Snapdragon_660_(SDM660)
22. linux-postmarketos-qcom-sdm660 — https://gitlab.nura.eco/nura/pmaports/-/tree/main/device/testing/linux-postmarketos-qcom-sdm660

**参考现象**
23. DB820c 相同报错（msm8996）— https://discuss.96boards.org/t/how-to-set-up-device-tree-for-second-camera-on-db820c/5320/2

---

## 10. 本地源码定位（便于直接改）

| 位置 | 内容 |
| --- | --- |
| `src/drivers/media/platform/qcom/camss/camss.c:5388-5396` | ISPIF 分配门（不含 CAMSS_660） |
| `src/drivers/media/platform/qcom/camss/camss.c:4995-5030` | 非 ISPIF 分支的 CSID→VFE 多对多建链 |
| `src/drivers/media/platform/qcom/camss/camss.c:5616` | `sdm660_resources`（含 `ispif_res`） |
| `src/drivers/media/platform/qcom/camss/camss.c:832-874` | `csiphy_res_660` 的 clock_rate 表（`csiX_phy` 为 `{0}`） |
| `src/drivers/media/platform/qcom/camss/camss-csiphy.c:137-190` | `csiphy_set_clock_rates()`，`timer_clk_rate` 被覆盖的 bug |
| `src/drivers/media/platform/qcom/camss/camss-csiphy.c:686-700` | `rate_set[]` 赋值（timer / csiX_phy / csiphyN） |
| `src/drivers/media/platform/qcom/camss/camss-ispif.c:422-468` | `ispif_select_clk_mux()`：写 `0xca00020` / `0xca00028` |
| `src/drivers/media/platform/qcom/camss/camss-ispif.c:1107` | `if (!camss->ispif) return 0;` |
| `src/drivers/media/platform/qcom/camss/camss-ispif.c:1113-1122` | 660 的 line_num=4（死代码） |
| `src/drivers/media/platform/qcom/camss/camss-ispif.c:1306-1340` | `ispif_link_setup()`：从 VFE line 推导 `interface`，从 CSID 推导 `csid_id` |
| `src/drivers/media/platform/qcom/camss/camss-vfe.c:878-905` | `vfe_pm_domain_off/on`：ISPIF 复位会触发的 `device_link_del(NULL)` |
| `src/drivers/media/platform/qcom/camss/camss-csid-4-7.c` | sdm660 用的 CSID ops（不是 4 月那批 GEN2/340/680 修复的对象） |
| `src/arch/arm64/boot/dts/qcom/sdm630.dtsi:2072-2200` | camss 节点：`ispif` reg/irq/clock 都已存在 |
| `dts/sdm660-oppo-r11s.dts:197` | 我们已加的 CAMSS TOP GDSC |
