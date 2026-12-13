# 恢复相机工作的入口（下次从这里开始）

状态：**2026-12-13 深夜暂停**。手机卡在 Debian（无 sshd），等换屏 + 恢复镜像刷入后继续。

## 0. 先恢复手机

见 [r11s-dualboot/docs/boot-fallback.md](../../r11s-dualboot/docs/boot-fallback.md)。
一句话：fastboot 刷 `r11s-dualboot/out/boot-recovery-force-arch.img`，或 TWRP 里
`echo arch > /data/roots-choice; echo 0 > /data/arch-boot-attempts`。

## 1. 内核树里已经改了什么

内核树：`/home/nt/项目/r11s-mainline/src/port-723/R11S-7.2.3-sdm660-Nan5heng`（不是 git 仓库）

| 文件 | 改动 |
| --- | --- |
| `drivers/media/i2c/imx398.c` | 新驱动，含 vendor 1003 条 init 表 + 两张模式表；每次写后 2 ms 间隔；CCI_REG8 语义 |
| `drivers/media/i2c/Kconfig` / `Makefile` | 增加 `CONFIG_VIDEO_IMX398` |
| `drivers/media/platform/qcom/camss/camss.c` | ① CAMSS_660 分配 ISPIF；② `csiphy_res_660` 的 `csiX_phy` 时钟率表填 269333333 |
| `camss-vfe.c` / `camss-vfe.h` | VFE genpd link 引用计数（`genpd_link_count`） |
| `camss-csiphy.c` | `timer_clk_rate` 只由名字含 timer 的时钟写；每个时钟用各自的 round_rate |
| `camss-csiphy-3ph-1-0.c` | 调试：`camss_csiphy_clk_mux_val` 模块参数 + 一行 dev_info |
| `camss-csid-4-7.c` | 调试：`camss_csid_tg_corectrl` 模块参数 + ISR dev_dbg |
| `camss-vfe-4-8.c` | 调试：reg_update / irq mask 的 dev_dbg |

上游补丁原文存在 `patches/camss-sdm660/`（`ce30e60c06`/`3003e7d2be`/`59f5191af4`/`4ecc3adc4a`）。

已部署：`/lib/modules/7.2.3-sdm660-NanoTurtle/.../imx398.ko`、`qcom-camss.ko`（带上述补丁）。

## 2. 恢复后第一步

```sh
# 手机
lsmod | grep -E 'imx398|qcom_camss'      # 应自动加载
media-ctl -p | grep msm_ispif            # 应出现 msm_ispif0..3

M=/dev/media0; F=SRGGB10_1X10/2304x1728
media-ctl -d $M -r
media-ctl -d $M -l '"imx398 5-0054":0 -> "msm_csiphy0":0[1]'
media-ctl -d $M -l '"msm_csiphy0":1 -> "msm_csid0":0[1]'
media-ctl -d $M -l '"msm_csid0":1 -> "msm_ispif0":0[1]'
media-ctl -d $M -l '"msm_ispif0":1 -> "msm_vfe0_rdi0":0[1]'
for s in '"imx398 5-0054":0' '"msm_csiphy0":0' '"msm_csiphy0":1' '"msm_csid0":0' \
         '"msm_csid0":1' '"msm_ispif0":0' '"msm_ispif0":1' '"msm_vfe0_rdi0":0'; do
  media-ctl -d $M --set-v4l2 "$s[fmt:$F]"
done
v4l2-ctl -d /dev/video0 --set-fmt-video=width=2304,height=1728,pixelformat=pRAA
v4l2-ctl -d /dev/video0 --stream-mmap --stream-count=2 --stream-to=/tmp/f.raw
```

判据：`/tmp/f.raw` 大小 = 2304*1728*2*帧数（RAW10 按 16bit 容器）。仍有 `VFE sof timeout`
就继续下面第 3 步。

## 3. 如果 ISPIF 还不够

1. **CSID `CORE_CTRL_1` 试 `0xF`**（vendor 写 0xF，mainline 写 0x9）：
   `camss-csid-4-7.c` 里 `val = phy->csiphy_id << 17; val |= 0x9;` → 对 CAMSS_660 改成 `|= 0xf`。
2. **CSIPHY D-PHY 差异**（`docs/research-csiphy.md` §3）：`cmn_ctrl7` 对 660 跳过 0x02、
   各 lane 补写 `MISC1=0`、clock lane `MISC1` 写 0。
3. **CSID 中断掩码 + 包计数**：vendor 用 `0x7f010800 | (lane_mask<<20)` 打开调试中断，
   然后 dump `IRQ_STATUS`(0x6c) 和包计数 `0x98/0x9C/0xA0`
   （代码在 `docs/research-csid.md` §6.2），用来区分"PHY 没给数据"和"CSID 解码了但没出去"。
4. `sdm660-mainline` fork 的 issue #270 是整套可用修复，遇到卡点可以直接对照/提问
   （Matrix `#sdm660-mainline:matrix.org`，M0Rf30 就是上游 CCS/IMX376 系列作者）。

## 4. 读之前先看

- `docs/camera.md` — 完整时间线与寄存器级证据（§7 是根因结论）
- `docs/research-mainline-status.md` — 上游/分支调研，含全部链接
- `docs/research-csid.md` — CSID 5.0 vs 4.7 的逐字段对照
- `docs/research-csiphy.md` — CSIPHY 3.5 寄存器图还原（含"0x104 块是 C-PHY"的结论）

## 5. 别踩的坑

- 不要再用 `/dev/mem` 读 **CSIPHY** 寄存器块（断电时读会把整机搞崩，已踩过一次）。
  CSID/VFE 的块读是安全的（实测过）。
- `rmmod imx398` 前必须先 `echo 5-0054 > /sys/bus/i2c/drivers/imx398/unbind`，
  否则"Module in use"，会误以为换了新模块其实没换。
- 开 ISPIF 必须同时有 genpd 引用计数补丁，否则 `ispif_reset()` 后崩溃。
