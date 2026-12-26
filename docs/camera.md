# OPPO R11s 主摄 IMX398 主线化记录

设备：OPPO R11s / R11st（OPPO_17011，SDM660 + PM660/PM660L），内核 7.2.3-sdm660-NanoTurtle。

> **最终实测结论（已打通）**：早期第 1–12 节将 `CCI1 / 0x54` 上的 EEPROM 误判为 IMX398；实机后置主摄实际硬件为 **Samsung S5K2P7（`CCI0 / 0x2d`）+ AK7374 VCM 对焦马达（`CCI0 / 0x0c`，复用 `asahi-kasei,ak7375` 驱动）**，已通过 `s5k2p7.ko` + 128 MiB CMA + 对比度对焦与 EXIF（`Model=OPPO R11st`）端到端打通，直接看后文第 13–18 节即可；前文保留为完整排错历史记录。

## 1. 硬件事实（来自 vendor 设备树与 vendor 内核源码）

vendor 设备树来源：recovery 分区里的 9 个 DTB（`dtc -I dtb` 反编译），
以及 OPPO 官方内核源码 `color597/android_kernel_oppo_sdm660-9`
中的 `arch/arm64/boot/dts/17011/sdm660-camera-sensor-mtp.dtsi`（17011 就是 R11s）。

后置主摄（camera@0）：

| 项目 | 值 |
| --- | --- |
| CSIPHY / CSID | csiphy0 / csid0 |
| CCI master | 0（vendor 编号）|
| MCLK | MCLK0，24 MHz，TLMM gpio32 复用 `cam_mclk` |
| RESET | TLMM gpio48（低有效）|
| VANA | TLMM gpio50 使能，pm660l_bob 3.3 V |
| VDIG | PM660L gpio4 使能，pm660_s5 1.35 V（vendor 里 min == max）|
| VIO | pm660_l11 1.78–1.95 V |
| EEPROM | 7 bit 0x50 / 0x51（cci0）|

**但实测主摄挂在 CCI1（`&cci_i2c1` == `/dev/i2c-5`），7 bit 地址 0x54，chip id 0x0016 = 0xb9。**
（vendor 表里 eeprom@2 写的是 0xa8/cci1，与本机实际不符；以实测为准。）

## 2. 两个关键坑（此前全部卡在这两处）

### 2.1 `CCI_REG16()` 是"数据宽度"，不是"地址宽度"

`include/media/v4l2-cci.h`：

```c
#define CCI_REG8(x)  ((1 << 16) | (x))   /* 1 字节数据 */
#define CCI_REG16(x) ((2 << 16) | (x))   /* 2 字节数据 */
```

地址宽度只由 `devm_cci_regmap_init_i2c(client, 16)` 决定。IMX398 是 16 位地址 +
8 位数据，所以**所有寄存器条目必须写 `CCI_REG8(addr)`**。早先把它们全改成
`CCI_REG16()`，结果每次写都发 2 个数据字节（写到 addr 和 addr+1），芯片返回
NACK，表现为 `Error writing reg 0x0301: -6`。只有 16 位数值寄存器
（VTS 0x0340、HTS 0x0342、曝光 0x0202、增益 0x0204/0x020e）才用 `CCI_REG16()`。

### 2.2 每次写寄存器后芯片会"失联"约 2 ms

实测（裸 i2c 传输测时间）：写成功后再立刻发下一笔传输必定 NACK；
间隔 ≥ 2 ms 后恢复正常，且写入的值确实生效。所以驱动里每个写操作后面都要
`usleep_range(2000, 2400)`。1003 条 init 表因此要 ~2.3 s（probe 总耗时 ~3.3 s）。

读操作没有这个问题，可以连续读。

## 3. 寄存器表来源

`/vendor/lib/libmmcamera_imx398.so`（vendor 分区 mmcblk1p67，只读挂载即可）
把寄存器表以 8 字节条目 `{u16 reg, u16 val, u32 pad}` 存在 .rodata 里：

| 用途 | 文件偏移 | 条数 |
| --- | --- | --- |
| init 序列 | 0xa484 | 1001（前面补 0x0100=0，末尾补 0x0100=0 → 1003）|
| 2304x1728 2x2 binning | 0xc5d90 | 144 |
| 4656x3496 全尺寸 | 0xdd4b0 | 137 |
| 4608x3456 | 0xae670 | 146 |
| 4096x2160 | 0xe9040 | 136 |

2304x1728 模式：4 lane RAW10，0x0307=0xf6（1476 Mbps/lane），HTS 5536，VTS 3552。
4656x3496 模式：4 lane RAW10，0x0307=0xc8（1200 Mbps/lane），HTS 5536，VTS 3544。

`vendor-camera/oppo-17011/lib/libmmcamera_imx398.so` 已存档，
`drivers/imx398.c` 里的表就是从它生成的。

## 4. 当前状态（2026-12-13）

- 驱动 `drivers/media/i2c/imx398.c`（约 2000 行，含完整 vendor 表）：
  - probe 成功：`IMX398 detected (chip id 0xb9)` → `IMX398 ready, 4 lanes, 2304x1728`
  - 初始化表 + 模式表全部写入成功
  - `s_stream(1)` 写 0x0100=0x01 成功，读回确认在 streaming
- 媒体管线：imx398 → msm_csiphy0 → msm_csid0 → msm_vfe0_rdi0 → /dev/video0，链路全部 ENABLED
- **未解决**：`v4l2-ctl --stream-mmap` 收不到帧，内核报
  `VFE sof timeout` / `VFE reg update timeout` / `VFE halt timeout`。
  CSIPHY 侧已确认：4 lane、link 738 MHz、settle=11、ctrl5=0xd5、PHY 已上电。

### 2026-12-13 晚补充证据（CSI-2 数据通路）

用动态调试（`echo 'module qcom_camss +p' > /sys/kernel/debug/dynamic_debug/control`）
抓到的关键事实：

1. 打开 CSID 内置测试图形发生器（`v4l2-ctl -d /dev/v4l-subdev3 --set-ctrl=test_pattern=1`，
   只留 `msm_csid0:1 -> msm_vfe0_rdi0:0` 链路）**同样收不到帧** → 说明问题不在
   传感器/PHY，而在 CSID→VFE 这一段。
2. 整段推流期间 VFE 只收到两次中断：
   `status0=0x80000000`（BIT31 RESET_ACK）和 `status1=0x00000100`（BIT8 BUS_BDG_HALT_ACK）。
   **没有任何 `line_n_REG_UPDATE`（status0 BIT(1)）和 `RDIn_SOF`（status1 BIT(29+n)）**。
   所以 `VFE sof timeout` / `VFE reg update timeout` 的根因是 VFE 根本没执行 reg update。
3. `/proc/interrupts`：推流期间 vfe0 中断计数只 +1，与上面吻合。
4. 媒体拓扑里**没有 msm_ispif 实体**——`sdm660.dtsi` 里根本没有 ispif 节点，
   `msm_ispif_subdev_init()` 被跳过。mainline 的 `ispif_res_660` 是存在的，
   说明上游本来预期 sdm660 有 ISPIF，但 DT 里缺失。
5. 硬件版本：`VFE:0 HW Version = 8.0.3`、`CSID:0 HW Version = 5.0.0`
   （camss 给 sdm660 选的是 `csid_ops_4_7` / `vfe_ops_4_8`，版本号与 ops 是否匹配待核实）。

### 2026-12-13 深夜：VFE/CSID 寄存器级证据

给 camss 打了调试打印（现已降为 dev_dbg，可用 dynamic debug 打开）后确认：

1. **VFE 的 reg update 命令确实下发了**：
   `vfe0 reg_update line0 wrote 0x00000002 readback 0x00000002` —— 写完能读回，
   说明 VFE 寄存器可访问、命令已写入，但**硬件不产生 reg_update 中断**。
2. **中断掩码是对的**：`MASK0=0x80000120`（BIT31 reset ack + BIT8 WM0 ping-pong
   + BIT5 RDI0 reg-update）、`MASK1=0x20000380`（BIT29 RDI0 SOF + BIT9 WM0 overflow
   + BIT7/8 violation/halt）。掩码和 ISR 判断的位一致，不是掩码问题。
3. **CSID 全程只有一次中断** `status=0x00000800`（BIT11 = reset ack），
   推流期间没有任何数据/错误中断。
4. 结论：**VFE 的 reg_update/SOF 中断依赖 CSI 输入有帧**，没有数据 → 没有 SOF，
   也就没有 reg_update 完成 → 两个 timeout 同时出现。所以根因仍然是
   "CSID 收不到 PHY 的包"，而不是 VFE 自身坏了。

### vendor 与 mainline 的 CSIPHY 差异（重要线索）

vendor DTB 里 csiphy 节点是：

```
compatible = "qcom,csiphy-v3.5";
reg = <0xc824000 0x1000 0xca00120 0x04>;   /* csiphy + csiphy_clk_mux */
clocks = ... 15 个，含 csiphy_timer_src_clk ...
qcom,clock-rates = <... 0x16e36000(384MHz) ... 0x100db355(269.33MHz) ...>;
```

- mainline 给 sdm660 用的是 `csiphy_ops_3ph_1_0`（**3ph v1.0**），而硬件是 **v3.5**，
  寄存器语义可能不完全一致。
- vendor 的 `csiphy_timer_src_clk` 固定 **269.333 MHz**，rate 表 `0x100db355`；
  mainline 的 `csiphy_res_660.clock_rate` 里有 {100M, 200M, 269.333M}，
  按 link_freq/4 选到了 **200 MHz**，导致 settle 算成 11（vendor 口径应为 17）。
  已把三份 csiphy res 的 rate 表改成只保留 `269333333`，settle 变为 17，
  但**仍然没有数据**，说明不是 settle 单因素。
- vendor csiphy 还开了 15 个时钟，mainline 只列了 6 个
  （top_ahb / ispif_ahb / ahb / csiphy0_timer / csi0_phy / csiphy_ahb2crif），
  值得核对是否少开了 PHY 内部时钟（例如 csiphy_clk_src / bimc_smmu 相关）。

### 下一步排查方向（CSI-2 数据通路）

0. **核对 csiphy v3.5 寄存器序列**：vendor 用 v3.5，mainline 用 3ph v1.0 的
   `csiphy_gen1_config_lanes()`（LNn_CFG1/2/3/5/6/7/8/9、CSI_LANE_CTRL15）。
   建议逐条对照 vendor 内核里 csiphy 的初始化序列（可在
   `color597/android_kernel_oppo_sdm660-9` 的 `drivers/media/platform/msm/camera_v2/csiphy/`
   找 `csiphy_3ph_hw_1_0.c` / `csiphy_3ph_hw_3_5.c` 之类文件）。
   这是目前最可疑的一环。
1. **补 ISPIF 节点**：在 `sdm660.dtsi`（或板级 dts）里加 `ispif@ca31000`
   （compatible "qcom,ispif-v3.0"，clocks/reg/irq 参照 `ispif_res_660`），
   让 camss 注册 msm_ispif，并把 csid→ispif→vfe 的链路接起来。
   这是目前最可疑的一环：sdm660 的 CSID 输出很可能是经 ISPIF 路由到 VFE 的。
2. 核对 `csid_ops_4_7` / `vfe_ops_4_8` 的寄存器偏移是否真的是 sdm660 的
   （CSID 报 5.0.0、VFE 报 8.0.3，与 ops 代次需要交叉验证）。
3. 在 VFE 侧打印 `VFE_0_BUS_CMD` 读写值和 `VFE_0_IRQ_MASK_0/1`，
   确认 reg_update 命令确实下发且掩码打开。
4. 换 4656x3496（1200 Mbps）模式，排除 1476 Mbps 下 PHY 时序问题
   （但测试图形也失败，优先级降低）。

## 5. 部署方法

```sh
# 编译
make LLVM=1 ARCH=arm64 M=drivers/media/i2c imx398.ko
# 手机
cp imx398.ko /lib/modules/$(uname -r)/kernel/drivers/media/i2c/
depmod -a
modprobe imx398        # udev 也会按 modalias 自动加载
```

调试开关 `imx398_keep_power=1`：probe 后停在上电状态不继续初始化，
方便用 `/dev/i2c-5` 直接从用户态读写寄存器。

## 6. 2026-12-13 末：找到 vendor 的 CSIPHY 驱动源码（关键）

来源：`arter97/android_kernel_xiaomi_sdm660`（同 sdm660 平台，Qualcomm camera_v2）
- `drivers/media/platform/msm/camera_v2/sensor/csiphy/msm_csiphy.c`
- `.../csiphy/include/msm_csiphy_3_5_hwreg.h`（**csiphy 3.5 的寄存器表**）

已存档到 `vendor-camera/xiaomi-sdm660-csiphy/`。

### vendor v3.5 的寄存器映射与 mainline 3ph-1.0 **不一致**

vendor 的 `struct csiphy_reg_3ph_parms_t csiphy_v3_5_3ph` 是按结构体顺序
**位置初始化**的（每个 `{addr, data}` 就是 `struct csiphy_reg_t`），所以能直接
还原出每个成员的真实地址：

| 成员 | 地址 | init 值 |
| --- | --- | --- |
| cmn_ctrl5 | 0x814 | 0x00 |
| cmn_ctrl6 | 0x818 | 0x01 |
| lnn_ctrl34 | 0x188 | 0x7f |
| lnn_ctrl35 | 0x18c | 0x7f |
| lnn_ctrl36 | 0x190 | 0x00 |
| lnn_ctrl1 | **0x104** | 0x06 |
| lnn_ctrl2 | **0x108** | 0x00 |
| lnn_ctrl3 | **0x10c** | 0x00 |
| lnn_ctrl5 | 0x114 | 0x20 |
| lnn_ctrl6 | 0x118 | 0x3e |
| lnn_ctrl7..11 | 0x11c..0x12c | 0x41,0x41,0x7f,0x00,0x00 |
| lnn_ctrl12..20 | 0x130..0x154 | 0x01,0x00,0x00,0x10,0x01,0x12,0xfe,0x01,0x00 |
| lnn_ctrl21..27 | 0x15c..0x174 | 0x33,0x02,0x48,0xa0,0x17,0x41,0x41 |
| ... | 0x178..0x1cc | 0x3e,0x00,0x00,0x7f,0x10 |

而 mainline 的 3ph-1.0 是：

```
CSIPHY_3PH_LNn_CFG1(n) = 0x000 + 0x100 * n     /* 每 lane 0x200 步进，pos*2 */
```

两边**每 lane 的基址差 0x100**：vendor 把"模拟前端/时序"寄存器放在 `0x104 + 0x200*i`，
mainline 只写 `0x000 + 0x200*i` 那一组（CFG1/2/3/5/6/7/8/9 + TEST_IMP + CTRL15）。

更关键的是 **settle 写在不同地址**：
- mainline：`LNn_CFG3(l)` = `0x008 + 0x200*pos`
- vendor：`lnn_ctrl2/ctrl3` = `0x108 + 0x200*i`（高字节/低字节分开写）

已做过两次实验（把 0x104..0x1CC 这段按 lane 写进去），**都没能让 VFE 收到 SOF**，
但实验里 settle 仍写在 mainline 的 0x008，没按 vendor 写到 0x108/0x10C。
**下一次应当把 settle 也写到 0x108/0x10C**，并且补上 vendor 的
`lnn_ctrl21/23/26/27`（0x15c/0x164/0x16c/0x170 一带，vendor 在启流时逐 lane 写）。

另外 vendor 的 init 数组末尾 `{0x0,0x0}` + `{0x700,0xC0}`：时钟 lane（0x700）
的 CFG1 初值是 0xC0，mainline 直接写 0xD7。

### 其它已排除项

- 2304x1728（1476 Mbps）和 4656x3496（1200 Mbps）两种模式都试过，都无 SOF
- CSIPHY timer 时钟改成 vendor 的 269.333 MHz（settle 11→17）无效
- 把 vendor 的 v3.5 模拟前端块整段写进去（单次/每 lane）无效

## 7. 2026-12-13 深夜：根因确定 —— upstream 把 SDM660 的 ISPIF 弄丢了

两条独立调研（`docs/research-mainline-status.md`、`docs/research-csid.md`）同时指向同一结论：

**`9d95baf9fc "media: camss: Make ISPIF subdevice optional"`（2021-03）把 `camss->ispif`
从内嵌结构体改成按版本分配指针，只给 `8x16/8x39/8x53/8x96`，SDM660 从此静默失去 ISPIF。**
v5.11/v5.12 里 SDM660 是有 ISPIF 的。

后果链条（实测吻合）：

1. `camss.c` 不分配 `camss->ispif` → `msm_ispif_subdev_init()` 第一行就 return 0；
2. `camss_link_entities()` 于是走 else 分支，直接连 CSID→VFE，**ISPIF 的 RDI 路由寄存器
   （`ISPIF_VFE_m_RDI_INTF_n_*`、`CSI_RDI_CLK_MUX_SEL`）从来没被写过**；
3. 所以 CSID 的 **test pattern 也到不了 VFE** —— 这正好解释了我们观察到的
   "CSID testgen 也无 SOF"，把 sensor/PHY 从嫌疑名单里摘掉了；
4. `sdm660-mainline` fork 已有整套修复（issue #270），并已在 Mi A2 / Redmi Note 6 Pro 上出图。

### 已应用的三个上游/分支补丁（本地 camss 已编译部署）

| 补丁 | 内容 | 位置 |
| --- | --- | --- |
| `ce30e60c06` | SDM660 也分配 ISPIF（2 行） | `camss.c` |
| `3003e7d2be` | VFE genpd link 引用计数（**必带**，否则 `ispif_reset()` 后 `device_link_del(NULL)` 崩溃，我们已实际踩到） | `camss-vfe.c` / `.h` |
| `59f5191af4` | CSIPHY 时钟率：`timer_clk_rate` 只由名字含 `timer` 的时钟写；`csiX_phy` 固定 269.333 MHz | `camss-csiphy.c` / `camss.c` |

应用后媒体图里已经出现 `msm_ispif0..3`，链路变成 `csid0 → ispif0 → vfe0_rdi0`。

### 另两个调研结论

- **CSID ops 没选错**：vendor 的 `qcom,csid-v5.0` 本身就跑 v3.5 寄存器图，和 mainline
  `csid_ops_4_7` 的地址/字段一致；唯一差异是 `CORE_CTRL_1` 低 4 位（mainline `0x9` /
  vendor `0xF`），属可疑但未证实项。
- **CSIPHY 的 `0x104..0x1CC` 那组是 C-PHY 寄存器**，不是 D-PHY；IMX398 是 D-PHY，
  所以之前那几次"把 0x104 块写进去"的实验本来就无效。mainline 的 D-PHY 配置与 vendor
  逐寄存器一致（只有 MISC1 / IRQ mask / ctrl7 几处小差异）。

### 待办

1. 恢复手机后验证 `csid0 → ispif0 → vfe0_rdi0` 是否能出帧；
2. 若还不行，试 `CORE_CTRL_1 = 0xF`（`csid-research` 建议的 Patch 3）；
3. 成功后再回头收拾：`arch-boot-attempts` 已经坑了我们一次（见 §8）。

## 8. 教训：headless 测试机不能有 "崩溃就回退 Debian" 的逻辑

两次调试崩溃（`/dev/mem` 读断电的 CSIPHY 块、ISPIF 未打 genpd 补丁）让
`/arch-boot-attempts` 涨到 2，initramfs 于是回退到 Debian，而 Debian 上没有 sshd，
手机彻底失联（有网、OPPO MAC、但 0 个端口开放）。

已修改 `/home/nt/项目/r11s-dualboot/initramfs/init`：

- 默认目标固定为 `arch`（不再读 `/roots-choice`）；
- 删掉 "arch 连续失败 2 次 → 回退 debian" 的分支，改成每次启动都清零
  `/arch-boot-attempts`；
- 仅保留 "Arch rootfs 挂不上 → debian / 紧急 USB ACM shell" 这道保险。

恢复镜像：`/home/nt/项目/r11s-dualboot/out/boot-recovery-force-arch.img`
（内核/DTB 取自当前 boot 分区镜像，只换了 initramfs）。

## 9. 2026-12-14：重大更正 —— 0x54 那个"IMX398"其实是 EEPROM

在修好启动菜单、重新拿回手机之后，做了一次决定性的验证：

**把传感器电源循环（驱动 unbind/rebind，rail 掉电再上电）后，之前写进"寄存器"的值还在：**

```
before:  R 0x3000 = 0x55   R 0x0307 = 0xf6
(unbind -> 掉电, bind -> 上电, 驱动重新写 init 表)
after:   R 0x3000 = 0x55   R 0x0307 = 0xf6   R 0x0016 = 0xb9
```

`0x3000=0x55` 是好几天前写进去的、而且**不在**我们驱动的 init 表里，电源循环后依然存在
—— 只有**非易失存储器**才会这样。真正的 CMOS 传感器掉电后寄存器会回到默认值。

旁证：

- vendor 设备树里 `eeprom@2` 叫 `imx350_cat24c64`，`qcom,slave-addr = <0xa8>`，
  `qcom,cci-master = <1>` → 7 bit 地址正好是 **0x54、在 CCI1**，与实测完全一致；
- 我们之前发现的"每次写后要等 ~2 ms 才能继续访问"，实际是 **EEPROM 的写周期**
  （24C64 典型 2–5 ms），不是传感器特性；
- "chip id 0xb9" 只是 EEPROM 偏移 0x16 处的字节。

**结论：之前所有"IMX398 detected / streaming"的结论建立在 EEPROM 上，全部作废。**
真正的主摄 IMX398 从来没有应答过。

## 10. 2026-12-14：真实的传感器没找到

用不同变体的引脚组合分别给相机上电，再扫 CCI0（i2c-4）和 CCI1（i2c-5），
结果始终只有 4 个 EEPROM 应答（i2c-4: 0x50/0x51；i2c-5: 0x54/0x5c）：

| 尝试 | MCLK | RESET | VANA | VDIG | 结果 |
| --- | --- | --- | --- | --- | --- |
| V1（vendor 主变体）| gpio32 / MCLK0 | 48 | 50 | pm660l 4 | 只有 EEPROM |
| V1 + VAF | 同上 + VAF gpio1 | | | | 只有 EEPROM |
| V1，使能极性反相 | 同上 | | 0 电平 | 0 电平 | 只有 EEPROM |
| V2（副摄变体）| gpio33 / MCLK1 | 46 | 35 | pm660l 3 | 只有 EEPROM |
| V3 | gpio34 / MCLK2 | 47 | 50 | pm660l 4 | 只有 EEPROM |

另外也确认了 ISPIF 这条路是好的：打开 ISPIF 后，**CSID0 内置测试图形能出帧**
（`2304x1728 RAW10`，2 帧 = 9,953,280 字节），所以 camss 的 CSID→ISPIF→VFE 已经完全打通。
之前"testgen 也无 SOF"是因为那时 ISPIF 还没启用。

### 现在的判断

- 电源轨（VIO/VANA/VDIG）和 MCLK 在各种变体下都试过了，传感器仍然不应答，
  EEPROM 却一直正常 → 传感器没有被正常供电/复位，或者**主摄模组根本没接上/已损坏**。
- 手机刚换过屏幕（拆过机），相机排线没插好 / 没插到位是很有可能的。
- 驱动本身（imx398.c）和 camss 的 ISPIF 修复都是可用的，只等真正的传感器出现。

### 下一步

1. **先确认硬件**：开机进入原厂 ColorOS（vendor/system 分区都在）看相机能不能用；
   或者打开手机检查主摄排线是否插好。
2. 若硬件正常，则回到"找传感器地址"：逐个变体上电 + 扫 CCI 总线（已经做过 3 个变体）。
3. 恢复后验证 ISPIF 管线时记得：**先确认传感器有应答**再谈出帧。

## 11. 2026-12-14 深夜：真正的传感器找到了 —— Samsung S5K2P7 @ CCI0 0x2D

顺着 vendor 内核日志（`/dev/disk/by-partlabel/logdump`）里的 EEPROM 识别结果：

```
msm_eeprom_read_sensor:1922: position 0, sensorID = 0x3d  sensor_name:s5k2p7sq
msm_eeprom_read_sensor:1922: position 1, sensorID = 0x1b  sensor_name:imx371
msm_eeprom_read_sensor:1922: position 2, sensorID = 0x3f  sensor_name:s5k2t7sm
```

这台 R11s 的主摄是 **Samsung S5K2P7**（16MP），不是 IMX398。vendor 设备树里 R11s 的
`camera@0` 节点也写着 `qcom,eeprom-src = <&eeprom0 &eeprom4>`，其中 `eeprom4` 就是
`s5k2p7sq_cat24c64`（0xa0 → 0x50，挂 CCI0）。

### 关键：复位脉冲

`reset-gpios` 是 `GPIO_ACTIVE_LOW`，之前驱动只是"让线保持高电平"，从来没有拉低过。
加上 **先拉低复位 → 上电 + MCLK 稳定 → 再释放** 之后，CCI0 上立刻出现：

- **0x2D = S5K2P7**（读 0x0000/0x0001 = 0x21 0x07 → chip id 0x2107）
- **0x0C = AK7374 对焦马达**（VAF 上电后才出现）
- 0x50 = 模块 EEPROM（s5k2p7sq_cat24c64）

### 已完成

- `drivers/s5k2p7.c`：S5K2P7 的 V4L2 子设备驱动（从 imx398 模板改），16-bit 大端寄存器，
  chip id 0x2107 @0x0000，复位脉冲 + VAF，2320x1744 模式，link freq 738 MHz。
  模式表来自 `libmmcamera_s5k2p7sq.so`（并参考 MTK 开源驱动 `s5k2p7mipiraw_Sensor.c` 补了
  init1/init2 两张公共初始化表）。
- DTS：`cci_i2c0` 0x2D + csiphy0 4-lane；`&cci_i2c1` 的旧 imx398 节点删掉。
- 状态：驱动 probe 成功（`S5K2P7 detected (chip id 0x2107)` / `S5K2P7 ready, 4 lanes, 2320x1744`），
  模式表写入后寄存器读回正确（0x0340=0x0e38、0x0342=0x1400、0x034c=0x0910、0x0114=0x0300），
  写 0x0100=1 进入 streaming 也能读回 0x01。
- 但 **CSIPHY/CSID 收不到任何数据**（VFE SOF timeout，CSID ISR 只有 reset bit），
  sensor 侧还在排查：试过 OPPO 模式表、MTK init1+init2、MTK preview 表、bank 选择(0x6028)、
  延时、link freq 700/738 MHz —— 均无 MIPI 输出。
- 已确认 CSID→ISPIF→VFE 链路本身是好的（CSID 内置测试图形成功出帧）。

### 下一步

1. 排查 sensor 为何不输出 MIPI：可能还缺某段初始化（如 PLL/模拟配置、0x6028 bank 语义），
   或 CSIPHY 配置（D-PHY settle / lane）对这颗粒子不对。
2. 可用 MTK 开源驱动（`s5k2p7mipiraw_Sensor.c`）做对照：它的 `streaming_control` 是
   `write 0x6214=0x7970; write 0x0100=1`，init 是 `0x6028=0x4000; 0x0100=0; delay 3ms` +
   init1 + init2，模式表是 preview/capture 那几张 37 项表。

## 12. MIPI 无输出排查记录（2026-12-14 深夜）

S5K2P7 已能 probe / 配置 / 进入 streaming（0x0100=0x01），但 CSIPHY 收不到任何信号
（CSID ISR 只有 reset bit、CSIPHY 无中断、VFE SOF timeout）。已排除 / 已试：

- 寄存器配置读回全部正确：0x0340=0x0e38、0x0342=0x1400、0x034c=0x0910、0x034e=0x06d0、
  0x0114=0x0300、0x030e=0x007c、0x0b0e=0x01、0x6214=0x7970、0x6028=0x4000
- mode 表：OPPO vendor 的 2320x1744 表 / MTK 开源驱动的 preview 表
- 初始化：MTK 开源驱动的 init1(51)+init2(122) 表；OPPO 小表 0x6028=0x4000,0x3098=0x0164,0x30c0=0x0300
- 流控：0x6028 bank 切换（0x2000/0x4000）、0x6214=0x7970、0x0b0e=0x01、延时
- CSIPHY：ctrl7=0x6（vendor 表值，mainline 原为 0x2）、timer 269.333MHz（settle=17）、
  lane 配置逐项核对（CFG1=0xd7、CFG3=settle、CFG4=0xa5、CFG5=0x52、CTRL15=0xb8 等）
- CSID：CORE_CTRL_1 = 0xf（vendor 值，mainline 0x9）
- 时钟：csiphy0 269.333MHz、csi0 200MHz、vfe0 120MHz、phytimer 269.333/200MHz 均开
- CSID 内置 testgen 经 ISPIF→VFE 出帧正常（链路本身 OK）

结论：**sensor 侧没有把 MIPI 打出来**（或 CSIPHY 对这颗粒子配置不对），还需继续找。
下一步候选：OPPO 小表 variant B（0x3098=0x0064,0x30c0=0x0000）；检查 0x300A/0x30D4 等
MIPI 相关寄存器语义；换 4608x3456 模式试；或用 vendor 的 ColorOS 相机 HAL 抓一次实际 I2C 序列。

## 13. 2026-12-15 00:00 —— 相机出图了 🎉

**S5K2P7 在 OPPO R11s 上跑通了**：`v4l2-ctl --stream-mmap` 能拿到 2320x1744 RAW10 帧
（5,064,576 字节 = 2904×1744，MIPI RAW10 packed），KDE 的 plasma-camera 拍出了照片
（8 张，已上传 OpenList `/本地文件/camera/`）。

### 关键改动（让 MIPI 出来的那几项）

1. **OPPO vendor 的初始化序列**（之前用的是 MTK 参考驱动的 init1/init2，不对）：
   - `0x6028=0x2000`、`0x0100=0x0000`（standby）、delay **16 ms**；
   - 38 条 OPPO init（file 0x15014）：`0x6214=0x7971, 0x6218=0x7150, 0xf51a, 0x3256, 0x3274,
     0x35aa, 0x35ce, 0x3276, 0x35ac, 0x35d0, 0x3092, 0x3088, 0x3816/0x3818, 0x37de, 0x31fa`
     以及 `0x602a/0x6f12` 间接块。
2. **OPPO 的 2320x1744 模式表**（file 0xc4d88，55 条）：`0x0340=0x0e38`（VTS 3640）、
   `0x0342=0x1400`（HTS 5120）、`0x034c/0x034e=0x0910/0x06d0`、`0x030e=0x71`、
   `0x300a=0x0001`、`0x0b0e=0x0000` 等。
3. **MIPI/CSI 小表 A**：`0x6028=0x4000, 0x3098=0x0164, 0x30c0=0x0300`（4-lane 变体）。
4. **stream on**：delay 1 ms 后写 `0x0100=0x0100`（16-bit 记录，等价于 0x0100=0x01）。
5. **link_freq = 700 MHz**（vendor `vt_pixel_clk=560MHz` → 4-lane RAW10 → 1.4Gbps/lane）。
6. `&camss` 补上 `vdda-supply = <&vreg_l1a_1p225>` / `vdd_sec-supply = <&vreg_l1b_0p925>`
   （MIPI 模拟供电；之前是 dummy regulator）。
7. CSIPHY clock lane 的 `MISC1` 置 `IS_CLKLANE`(0x4)（vendor D-PHY 值；之前被写成 0）。

### 后续修复

- **`analogue_gain` 单位**：KDE plasma-camera 用 1/1000 单位（1000=1×），之前驱动按原始
  寄存器值 0..65535 暴露，app 设 33532 → 0x0204 写非法值 → 画面暗、水平条纹。
  现已改为 1000..32000（1×..32×），写寄存器 `val*32/1000`（0x20=1×, 0x400=32×）；
  去掉 digital_gain 控件；VBLANK 改变时 exposure 上限跟随帧长更新。
- 已确认 32× gain 能把平均亮度从 65 提到 78、max 从 72 提到 171（暗环境下）。

### 文件

- `drivers/s5k2p7.c`（OPPO init/mode/MIPI 表 + 正确的 stream 流程）
- `dts/sdm660-oppo-r11s.dts`（cci_i2c0 0x2d + camss supplies）
- boot 镜像：`/tmp/boot-s5k2p7-v2.img`（内核 + 新 DTB + 图形菜单 initrd）

## 14. 已知待办（以后处理）

- **颜色**：目前出图偏灰绿/色彩不对（sensor 的 Bayer 顺序或 AWB 未对上；KDE 相机
  plasma-camera 的 debayer/WB 只是按 V4L2 的 SRGGB10 猜测）。待办：确认 S5K2P7 的
  Bayer 顺序（0x0101 mirror/flip、0x0344/0x0346 偏移等），必要时在 DTS/驱动里把
  media bus code 改成正确的 `SRGGB10`/`SGRBG10`/`SGBRG10`/`SBGGR10`，或由上层做 AWB。
- **方向**：当前输出为 2312x1744 横向；用户把照片顺时针转了 90° 后使用
  （如果要让驱动/相机直接出竖图，可加 mirror/flip 或让 app 设置 V4L2_CID_ROTATE）。
- 每帧 5,064,576 字节（2904x1744，MIPI RAW10 packed，stride 2904 = 2320*10/8 + 4 对齐）。

## 15. 颜色 / 方向 / CMA（2026-12-15 00:50 完成）

- **Bayer 顺序是 GBRG**（不是 RGGB，也不是 GRBG）：媒体总线 code `MEDIA_BUS_FMT_SGBRG10_1X10`
  （V4L2 `pGAA`）。之前按 RGGB 解 → 蓝发变绿；改成 GRBG 后 R/B 互换；最终 **GBRG** 正确。
- **方向**：传感器原生输出左转 90°。DTS 传感器节点加 `rotation = <270>`，驱动里用
  `v4l2_fwnode_device_parse()` + `v4l2_ctrl_new_fwnode_properties()` 注册
  `V4L2_CID_CAMERA_SENSOR_ROTATION`；plasma-camera 读 `properties::Rotation` → 软件顺时针转 90°
  → 预览/照片正立、竖构图（1744×2312）。
- **CMA 128 MiB**：32 MiB 默认 CMA 在显示缓冲占用后不够相机（libcamera 软件 ISP 要 16 MiB 帧缓冲），
  表现为 `dma-heap allocation failure` → plasma-camera “The configuration is not valid”。
  DTS 加 `linux,cma`（`size = 0x8000000`, `linux,cma-default`）。
- plasma-camera 日志里 “Camera offset orientation: 270” 确认 Rotation 生效；
  image_0020（1744×2312 竖图）颜色方向都正确（蓝发/红蝴蝶结/红眼）。

## 16. 对焦（AK7374 VCM）现状

- `ak7375` VCM 驱动（`CONFIG_VIDEO_AK7375=m`，树里自带）已编译并加载；DT 在 `&cci_i2c0` 加
  `camera-lens@c`（compatible asahi-kasei,ak7375, reg 0x0c）+ 两个占位 fixed regulator
  （VAF 实际由 sensor 的 `vaf-gpios` gpio1 上电），sensor 节点加 `lens-focus = <&vcm_ak7374>`。
- 结果：`ak7375 4-000c` 作为 lens 实体注册（ancillary link 到 sensor，libcamera 可发现），
  其 `/dev/v4l-subdev` 暴露 `focus_absolute`（0..4095）。
- **限制**：libcamera 0.7.2 的 simple pipeline + `ipa_soft_simple` **没有 AF 实现**
  （simple.cpp 不处理 lens，ipa_soft_simple 无 AF 符号），plasma-camera 的 AF 控件不可用。
  只能手动 `v4l2-ctl -d /dev/v4l-subdevN --set-ctrl=focus_absolute=...` 或自己写对比度 AF。
- 曾用 13 个位置做对比度扫描，但当时画面全黑无纹理（帧 min61/max73），锐度无变化，未验证成功。

## 17. plasma-camera fork with contrast AF

- 源码：KDE plasma-camera master（`/root/plasma-camera-src` on phone），在手机上用
  KF6 6.32 / Qt 6.12 / libcamera 0.7.2 构建（cmake + ninja）。
- 改动（`patches/plasma-camera-r11s-af.patch`）：
  - `PlasmaCameraManager` 新增 `Q_INVOKABLE startAutofocus()`、`afRunning` 属性、
    `afFinished(focus, sharpness)` 信号；在 `processViewfinderFrame()` 里驱动扫描：
    粗扫 0..4095 步长 256，再在最佳点 ±256 内步长 64 细扫；锐度 = 400px 灰度图的平均梯度；
    VCM 通过 sysfs 找 `ak7375` subdev，直接 `VIDIOC_S_CTRL(V4L2_CID_FOCUS_ABSOLUTE)`，
    fd 保持打开（避免 ak7375 suspend 把镜头归零）。
  - `CameraControls.qml`：在快门左侧加 "AF" 按钮（运行中变蓝、禁用）。
- 安装：`/usr/local/bin/plasma-camera`（PATH 优先于 `/usr/bin/plasma-camera`，
  桌面菜单里的 Camera 直接启动改版）。原版保留在 `/usr/bin/plasma-camera`。
- 预览走 libcamera software ISP（swisp debayer+AWB+AGC），比自写 Qt app 流畅。

## 18. plasma-camera EXIF

- `writeExifData()` 扩展：Make=OPPO、**Model=OPPO R11st**、Software、ImageDescription、
  Orientation=1、ExifVersion=0232、ExposureProgram=2、FNumber=17/10、FocalLength=40/10、
  FocalLengthIn35mmFilm=26、ColorSpace=1、WhiteBalance=0、LensModel="Samsung S5K2P7"，
  手动曝光/增益时补 ExposureTime / ISO；原有 DateTime/OffsetTime 保留。
  每次拍照后由 `processCaptureImage()` 自动调用。
