# OPPO R11s 基带（Modem / MSS）调研

## 结论速览（2026-12-18 实测）

| 项 | 状态 |
| --- | --- |
| 固件 | `/lib/firmware/{mba.mbn,modem.mdt,modem.b00..}` 齐全；mba 区 0x94a00000（2 MiB）、mpss 区 0x8ac00000（126 MiB） |
| remoteproc | `4080000.remoteproc` = MSS，绑 `qcom-q6v5-mss`，**state=running**（~53.8 s up） |
| QMI/QRTR | **通** — `qmicli -d qrtr://0 --dms-get-model` OK；`/dev/qrtr-tun`；CONFIG_QRTR_SMD/TUN=y + 自定义 `QRTR_OPPO_REANNOUNCE` |
| 操作模式 | 初始 `shutting-down` → `--dms-set-operating-mode=online` 后 **online** |
| SIM/UIM | **无响应** — `Card state: error: no-atr-received (3)`（两路卡） |
| 网络注册 | `nas-get-serving-system` → not-registered-searching |
| 数据通路 | **缺** — `# CONFIG_QCOM_IPA is not set`；`ip link` 只有 lo/wlan0；rmnet=m 未加载 |
| 用户态 | ModemManager 已安装但 **disabled/inactive**；qmicli/mbimcli/mmcli 都在 |
| CDSP | offline（`cdsp.mdt` 缺，与基带无关） |

## 启动链路（已经工作）

1. DTS：`&remoteproc_mss { firmware-name = "mba.mbn", "modem.mdt"; status = "okay"; }`
   —— 注意 OPPO 的 PIL 布局与 mainline 默认不同（mpss@0x8ac00000 / adsp@0x92a00000 /
   mba@0x94a00000 / cdsp@0x94c00000；DTS 里已 delete 并重设 adsp/mba/cdsp_region）。
2. kernel：`qcom-q6v5-mss` 加载 MBA→MPSS：
   ```
   remoteproc0: powering up 4080000.remoteproc
   remoteproc0: Booting fw image mba.mbn, size 242352
   qcom-q6v5-mss: MBA booted without debug policy, loading mpss
   remoteproc0: remote processor 4080000.remoteproc is now up
   ```
3. glink/QRTR：`/dev/qrtr-tun` + `/sys/bus/qrtr/devices/0-*` 节点；QMI 走 SMD/GLINK。
4. `ipa@14780000`（compatible `qcom,ipa-lite-v2.6`）**没有任何驱动匹配** —— 只是占位，
   注释说“SDM660 uses the IPA 2.6-lite path for the modem/WCN startup handshake”。

## 缺什么

### 1. IPA / rmnet（数据通路）
- `CONFIG_QCOM_IPA` 未开；mainline `drivers/net/ipa/` 只支持 sdm845 及以后，
  没有 SDM660 的 IPA 2.6-lite 数据。
- 需要移植 vendor 的 `ipa_v2.6`（或写 ipa-lite 驱动）+ `rmnet`（`CONFIG_RMNET=m` 已有，
  模块没加载）。只有 IPA 起来才有 `rmnet_data*` 接口。

### 2. ModemManager / 网络注册
- `systemctl enable --now ModemManager`，再用 `mmcli -L` / `mmcli -m 0` 看；
  MM 会走 QMI 做 SIM 初始化、网络注册。
- 也可以先用 `qmicli -d qrtr://0 --dms-set-operating-mode=online` 手动把 modem 拉起。

### 3. SIM（no-ATR）
- modem online 后 `uim-get-card-status` 仍是 `no-atr-received`。
- 方向：查 UIM 供电（SDM660 上 SIM LDO 在 PMIC，通常由 modem 侧控制）、
  卡槽/卡座检测 GPIO、以及 modem 的 UIM 服务是否起来。
- 两个卡槽都报同样错误，更像供电/时钟没给，而不是单卡问题。

## 参考

- DTS：`arch/arm64/boot/dts/qcom/sdm660-oppo-r11s.dts`（remoteproc_mss / ipa / r11s_sharedmem）
- kernel：`drivers/remoteproc/qcom_q6v5_mss.c`、`drivers/soc/qcom/qrtr*`、`drivers/net/ipa/`
- vendor：`/vendor/firmware/{mba,modem}.*`、`/vendor/lib64/libqmi*`、
  ColorOS 的 `libqmi_cci` / `libqmi_client_qmux`（QMI 协议栈）
