# CPU 调频（cpufreq / OSM）启用记录

## 结论

R11s 现在使用 **OSM（Operating State Manager）+ cpufreq-dt + schedutil** 动态调频：

```
policy0 (Silver, cpu@0-3 节点):  max 1.84 GHz
policy1 (Gold,   cpu@100-103 节点): max 2.21 GHz
```

开机自动生效（arch_initcall 阶段完成 OSM 点火，deferred probe 后 cpufreq 绑定）。

## 之前为什么没有 cpufreq

1. `sdm660.dtsi` 里 8 个 CPU 节点的 `operating-points-v2` 被 `/delete-property/` 删除
2. 本机 DTS 原本用 `r11s,osm-readonly` 跳过 OSM bring-up，
   导致 OSM 时钟驱动不注册 `perfcl_clk` / `pwrcl_clk`
3. CPU 节点的 `clocks = <&clock_cpu PERFCL_CLK>` 因此 `clk_get()` 永远返回
   `-EPROBE_DEFER`
4. cpufreq-dt 的 OPP 表初始化失败 → 设备一直 deferred → CPU 跑在 bootloader 固定频率

定位证据（内核日志 / 诊断模块）：

```
cpudiag: cpu0 clk_get(NULL) ERR -517
osm_go_live: osm-live: [0] clocks registered
osm_go_live: osm-live: OSM is LIVE
```

## 改动

DTS（`dts/sdm660-oppo-r11s.dts`）：

1. 删除 `r11s,osm-readonly;`（让 OSM 开机点火并注册时钟）
2. 删除 `r11s,perfcl-fixed-l` / `r11s,perfcl-fixed-src` 静态固定频率配置
3. `perfcl_opp_table` 扩展到 speedbin1 全档：
   300 MHz / 1113.6 / 1401.6 / 1747.2 / 1958.4 / 2150.4 / 2208
4. `pwrcl_opp_table` 扩展：
   300 / 633.6 / 902.4 / 1113.6 / 1401.6 / 1536 / 1747.2 / 1843.2
5. OPP 表里**不要**写 `opp-microvolt`：CPU 无 `cpu-supply`，带 microvolt 会让
   `dev_pm_opp_of_cpumask_add_table()` 返回 `-EPROBE_DEFER`；实际电压由 OSM 的
   LUT/SAW 内部写 PMIC。

## 验证

```sh
for p in /sys/devices/system/cpu/cpufreq/policy*; do
  echo "$(basename $p): gov=$(cat $p/scaling_governor) max=$(cat $p/scaling_max_freq)"
done
sudo dmesg | grep -E "OSM is LIVE|speed bin"
```

预期输出：

```
policy0: gov=schedutil max=1843200
policy1: gov=schedutil max=2208000
osm-live: OSM is LIVE
using perfcl speed bin 1 pvs_ver 0
```

## 备注 / 风险

- speedbin 由 efuse 读取（本机为 speedbin 1 / pvs 0），电压表与 OSM LUT 匹配
- 满速运行温度约 35–47°C，长时间高负载会升频到 2.2/1.84 GHz
- 仍需关注 dmesg 中 `[dpu] cmdenc kickoff wait ~30ms`（显示路径掉帧，与 CPU 无关）
- 回滚：刷回旧的 boot 镜像（不做 OSM 点火、静态固定频率）

## 超频尝试（2026-12-02，已回滚）

参考 Snapdragon_Tools_4.0（Android TWRP 工具）里的 SDM660 OSM 超频元组，
往 mainline DTS 的 speedbin1 表追加了 OC 档位：

```
perfcl(Gold):  原厂 2.208 → 追加 2.304 / 2.3616 / 2.4576 / 2.496 / 2.5536 / 2.5728 / 2.592 GHz
pwrcl(Silver): 原厂 1.8432 → 追加 1.9584 / 2.1504 / 2.208 GHz
电压 corner 沿用工具元组（最大 corner 7）
```

结果（performance governor，sysbench CPU）：

| 项目 | 原厂档 | OC 档 |
|---|---|---|
| Gold 单线程 | 220.85 | 211.98 |
| Silver 单线程 | 119.33 | 117.08 |
| 8 线程 | 1366.44 | 931.64 |

**结论：mainline 下超频无效反而更慢。** OC 频率在 corner 7 电压下欠压，CPU 出现
时钟拉伸（clock stretching）；多核负载下更明显。厂商工具可行是因为厂商内核带
CPR 动态电压调节，而 mainline 只有固定 OSM speedbin LUT，无法为 OC 频率补电压。

已回滚到原厂满速 2.208 / 1.8432 GHz（boot-live.img）。
