# OPPO R11s 指纹（Goodix）驱动调研

## 结论速览

- **模块**：Goodix 指纹（`oppo_fp_common` 的 ID 表 `{1,1,0}` → **GOODIX_5288**；
  vendor logdump：`gf_spi: register goodix_fp_ok`、`fpc1020 ... found not fpc sensor`、
  `fp_register_proc_fs check: fp_id0=0, fp_id1=1, fp_id2=1, fp_id3=0`）。
- **内核驱动**：OPPO 自家的 `goodix_fp`（platform 总线，**不是** SPI 驱动），提供 `/dev/goodix_fp`，
  只负责 **供电 / 复位 / 中断 / 时钟 / 事件上报**；**真正的 SPI 数据通路不在内核里**。
- **数据通路在 TEE（QSEE）里**：HAL 服务 `vendor.oppo.hardware.biometrics.fingerprint@2.1-service`
  链接 `libQSEEComAPI.so`，通过 QSEE 加载 `/vendor/firmware/{a,b}_goodix.mdt`（Goodix TA）
  完成 SPI 读图和指纹比对/存储。
- **mainline 现状**：内核没有这个 driver，也没有 QSEE/TEE 栈 → 指纹在 mainline 上基本不可用；
  要驱动需要（a）移植 goodix_fp 的 GPIO/电源部分 +（b）解决 TEE 或自己实现 SPI 协议。

## 硬件连接（vendor DT, `arch/arm64/boot/dts/17011/sdm660-mtp.dtsi` @soc）

```dts
oppo_fp_common {
    compatible = "oppo,fp_common";
    oppo,fp-id1 = <&tlmm 62 0x00>;
    oppo,fp-id2 = <&tlmm 74 0x00>;
    oppo,fp-id3 = <&tlmm 77 0x00>;
};
goodix_fp {
    compatible = "goodix,goodix_fp";
    interrupt-parent = <&tlmm>;
    interrupts = <72 0>;
    goodix,gpio_irq   = <&tlmm 72 0x1>;   /* IRQ, active high */
    goodix,gpio_reset = <&tlmm 20 0x0>;   /* reset */
    ldo5-supply       = <&pm660l_l5>;     /* 2.96V, 150mA */
    pinctrl-0 = <&gpio_goodix_irq_default>;
};
/* 备选方案：fpc_fpc1020（fpc,irq-gpio tlmm 72; fpc,vdd_en tlmm 40; vdd_io pm660_l13） */
```

- 复位：`gpio 20`，序列 `set 0 → mdelay(5) → set 1 → mdelay(delay_ms)`
- 中断：`gpio 72`（threaded IRQ）
- 电源：`pm660l_l5` = **2.96 V**（`vreg_setup("ldo5", 2960000, 2960000, 150000)`），
  上电后 `msleep(30)`
- 识别：`oppo_fp_common` 读 `gpio 62/74/77` → 查 17011 表：
  `{0,0,0}=FPC1270, {0,1,0}=FPC1023, {0,1,1}=FPC1022, {1,0,0}=FPC1023,
   {1,0,1}=GOODIX3268, {1,1,0}=GOODIX5288, {1,1,1}=FPC1022`
  → 本机 `fp_id=(0,1,1,0)` → **GOODIX_5288**。

## 内核驱动（`drivers/input/misc/oppo_fp_drivers/goodix_fp/`）

源：`mmyes1145/android_kernel_oppo_sdm660_4.4.153`（R11s/17011 同款）。

- `gf_spi.h` 里 `#define USE_PLATFORM_BUS 1`（`USE_SPI_BUS` 注释掉）→ **platform driver**，
  `gf_probe(struct platform_device *pdev)`，`of_match "goodix,goodix_fp"`。
- 设备节点：`/dev/goodix_fp`（`misc` 风格，major 动态，class `goodix_fp`）。
- ioctl（magic `'g'`）：`INIT/EXIT/RESET/ENABLE_IRQ/DISABLE_IRQ/ENABLE_SPI_CLK/
  DISABLE_SPI_CLK/ENABLE_POWER/DISABLE_POWER/INPUT_KEY_EVENT/ENTER_SLEEP_MODE/
  GET_FW_INFO/REMOVE/CHIP_INFO/NAV_EVENT/WAKELOCK_*`。
- 中断 → 用户态：**netlink**（`GF_NETLINK_ENABLE`，`GF_NET_EVENT_IRQ`）+
  `input` 事件（导航键 `KEY_UP/DOWN/...`）。
- 开机/熄屏通知：`fb_notifier`（`goodix_fb_state_chg_callback`）+ wake_lock。
- **驱动里没有任何 SPI 读写代码**（去掉 `USE_SPI_BUS` 后就没有 spi_sync）。
  用户态 HAL 通过 QSEECom 走 TEE 访问传感器。

## 用户态（vendor/system 分区）

- `/vendor/bin/hw/vendor.oppo.hardware.biometrics.fingerprint@2.1-service`（346 KB）
  → 打印 "goodix fingerprint" / "oppo.goodix.fp"；链接 `libQSEEComAPI.so`、
  `vendor.oppo.hardware.biometrics.fingerprint@2.1.so`、`libhardware.so`。
- `/vendor/firmware/a_goodix.mdt` + `a_goodix.b00..b07` 与 `b_goodix.*`（各 ~7 KB）
  —— ELF32 ARM 的 **Goodix TA 固件**（QSEE 加载，`a_`/`b_` 两套）。
- init：`/system/etc/init/android.hardware.biometrics.fingerprint@2.1-service.oppogoodix.rc`
  （`class late_start`，`chown system system /dev/goodix_fp` 等）。
- `qseecom_region` 20 MiB reserved memory。

## 在 mainline 上驱动指纹要做什么

1. **内核 driver**：移植 `goodix_fp`（platform）——LDO5（pm660l_l5，2.96V，150mA）、
   reset GPIO20、irq GPIO72、`/dev/goodix_fp` ioctl + netlink + input + fb notifier。
   （这一步可以照抄 vendor 代码，工作量小。）
2. **数据通路（难点）**：
   - 原厂走 **TEE**（`libQSEEComAPI` + a_goodix/b_goodix TA）——mainline 没有 QSEE/TEE 栈，
     也没有 Goodix TA 的加载/通信接口；
   - 另一条路：在内核里直接做 SPI（需要知道 Goodix 5288 的 SPI 时序/寄存器协议——
     vendor 驱动里没有；要参考 Goodix 公开的 Linux 驱动 `gf_spi`/`gf_platform`（如
     其它手机的 mainline goodix_fp 实现）重新实现，然后用户态做图像/比对——工作量大）。
3. 电源/GPIO 部分可参考：`pm660l_l5`（=R11s 主板上 2.96V LDO）、`tlmm 20/72`。

## 参考

- `mmyes1145/android_kernel_oppo_sdm660_4.4.153`
  - `drivers/input/misc/oppo_fp_drivers/goodix_fp/{gf_spi.c,gf_platform.c,gf_spi.h}`
  - `drivers/input/misc/oppo_fp_drivers/oppo_fp_common/oppo_fp_common.c`
  - `arch/arm64/boot/dts/17011/sdm660-mtp.dtsi`
- 本机 vendor 分区：`/mnt/vendor/firmware/{a,b}_goodix.*`、
  `/mnt/vendor/bin/hw/vendor.oppo.hardware.biometrics.fingerprint@2.1-service`、
  `/mnt/system/system/etc/init/android.hardware.biometrics.fingerprint@2.1-service.oppogoodix.rc`
- vendor logdump（`/dev/disk/by-partlabel/logdump`）：`gf_spi` / `fp_id` / `fpc1020` 行
