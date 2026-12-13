# OPPO R11s 主摄 IMX398 主线化记录

设备：OPPO R11s / R11st（OPPO_17011，SDM660 + PM660/PM660L），内核 7.2.3-sdm660-NanoTurtle。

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

### 下一步排查方向（CSI-2 数据通路）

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
