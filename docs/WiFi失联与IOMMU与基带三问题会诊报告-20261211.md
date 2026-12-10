# WiFi 失联 / IOMMU 告警 / 基带误判 —— 三问题会诊与修复报告

**日期**：2026-12-10 ～ 2026-12-11
**设备**：Samsung SM-G9209（Exynos 7420 + 外挂 Qualcomm MDM9635）
**系统**：mainline Linux `7.4.0-rc5-dirty-camera #15` + Debian 13
**方法**：三个并行子代理独立取证，主 agent 交叉验证并统一实施

---

## 〇、一页结论

| # | 我最初以为 | 实际根因 | 状态 |
|---|---|---|---|
| **1** | WiFi 固件 MSGBUF 失步，每 16 分钟一次 | **PCIe0 控制器的 DBI 寄存器域整体读回 `0xffffffff`** —— 主机侧观测通道本身死了；"16 分钟周期"不存在 | ⚠️ 已用 cmdline 改善观测；**根治待查（最大嫌疑：内核 #15 把 pcie1 时钟换成 `fixed-clock` 桩）** |
| **2** | — | `exynos_iommu_map_identity()` 无幂等判断 → 每次点屏重复映射同一段 → WARN + 半映射 | ✅ 已修（+72/−7，编译干净） |
| **3** | modem 每 106 秒重启，volte 因此崩 29 次 | **modem 一次都没重启**；106 秒是基带自己的运行期 EFS 回写。volte 崩的真因是 **SIM 卡完全没被基带看到** | ✅ 定性纠正；修复方案已给 |

**⇒ 三个问题里有**两个**是我先前的判断错了，一个（cmdline 相关）连文档里的旧结论也是错的。本报告逐条记录证据与更正。**

---

## 一、WiFi：不是固件失步，是 PCIe0 寄存器域失联

### 1.1 决定性证据

```bash
root@g9209:~# setpci -s 0000:01:00.0 00.l        # WiFi 端点
ffffffff
root@g9209:~# setpci -s 0000:00:00.0 00.l        # WiFi 根端口（同一控制器）
ffffffff
root@g9209:~# setpci -s 0001:01:00.0 00.l        # 对照组：modem 端点（PCIe0，同驱动同代码路径）
a574144d                                          # ← 正常
```

读 `sysfs` 的 config 也是全 `ff`：

```bash
head -c 64 /sys/bus/pci/devices/0000:01:00.0/config | hexdump -C
00000000  ff ff ff ff ff ff ff ff  ff ff ff ff ff ff ff ff  |................|
*
```

**⇒ 这条硬在：根总线 config 走驱动的 `exynos7420_pci_ops.read` → `exynos7420_pcie_rd_own_conf()` → `dw_pcie_read_dbi()`，**不经过 link_up 判断、不经过 iATU**，是对 DBI 的直接 MMIO 读。读到全 1 = 寄存器域不响应。**

**⇒ 旁证**：上一个 boot 的 pstore 里 `iATU: unroll T, 8 ob, 8 ib, align 0K, limit 0G`（正常应为 `unroll F, 3 ob, 5 ib, align 4K, limit 4G`）—— 同样是裸读全 1 的症状。

**⇒ FLR 不是肇事者**：`Device config space inaccessible` 出现在 reset 之前 1 ms（t=1496.329 vs 1496.328），那次 reset 之前 config 已经读不到了。

### 1.2 中断侧：端点已不再发 MSI

```
58:  1177  1510  DW-PCI-MSI-0000:01:00.0  0  Edge  brcmf_pcie_intr   ← 真的 brcmf 中断（MSI）
47:  1177  1510  GIC-0                    237 Level exynos7420-pcie   ← GIC 父中断
```

**⇒ 两者自失联起完全冻结，不再增长。同期 modem 的 80/84 从 5166 → 7214 在涨 —— 采样方法没问题。**

**⇒ ⚠️ 更正：之前把 `wifi-recover` / `g9209-wifi-pcie-tune` 的调优对象设成 **IRQ 47** 是错的。**
brcmf 用的是 **IRQ 58（MSI）**，41 只是 GIC 父中断。改 47 的亲和性对 WiFi 没有意义（无害但无用）。

### 1.3 "16 分钟周期"不存在

| boot | 连上 WiFi 后存活 |
|---|---|
| **boot -5** | **115,849 秒（32 小时），0 条 msgbuf 超时** |
| boot -4 | 965.5 s |
| boot -3 | 1,933.7 s |
| boot -1 | 3,157.7 s |
| boot 0 | 3,428.3 s 起持续 |

**⇒ 有 960 秒定时器的话，boot -5 该犯几百次。没有这种定时器，`brcmfmac` 里也不存在 ~960 s 的常量（最长 `BRCMF_ESCAN_TIMER_INTERVAL_MS = 10000`）。**

**⇒ "每 2 秒一条超时"的真身找到了：**

```c
/* brcmfmac/msgbuf.c */
#define MSGBUF_IOCTL_RESP_TIMEOUT  msecs_to_jiffies(2000)
```

**⇒ 这是**单条 dcmd 的等待超时**。条与条的实际间隔有 2/3.7/5/6 秒抖动，由 wpa_supplicant 的扫描重试节奏驱动，不是固定周期。**

### 1.4 免重启恢复：全部无效

| 手段 | 结果 |
|---|---|
| `nmcli connection up`（wifi-recover v4 已试 7 次） | 无效 |
| `echo 1 > .../01:00.0/reset`（FLR） | **失败**：`not ready 65535ms after bus reset; giving up`。根因：该端点 `reset_method = bus`，**没有 FLR、没有 PM reset**，唯一的路是 SBR，而 SBR 需要链路 |
| `rmmod/insmod` | 不可能，`modinfo` 显示 `filename: (builtin)` |
| rescan / 根端口 pm reset | 未测，高风险无收益 |
| `unbind` 端点 / `unbind 157b0000.pcie` | 禁令项（实测会进 D3cold 丢失 / 让 UFS 失去时钟） |

**⇒ 唯一有希望的是：给驱动加一个 debugfs 钩子，重跑 `gates_set(on) + power_on + start_LTSSM`（这三个函数都在驱动里，只是没有触发器）。这需要改内核。**

**⇒ 所以：现在只能重启。**

### 1.5 最关键的缺失：本机构建下没有任何固件侧观测通道

```
# CONFIG_BRCMDBG is not set
# CONFIG_BRCM_TRACING is not set
# CONFIG_CFG80211_DEBUGFS is not set
# CONFIG_DYNAMIC_DEBUG is not set
CONFIG_LOG_BUF_SHIFT=17        ← 128 KiB
```

**⇒ 没有 `CONFIG_BRCMDBG` 时 `debug.o` 根本不编（`Makefile:43`），`brcmf_debugfs_init()` 符号不存在 → `/sys/kernel/debug/brcmfmac/` 永远不可能出现，`brcmf_dbg()` 编译成 `no_printk`。**

**⇒ 这是本报告最重要的方法论结论：过去所有关于"MSGBUF 失步"的定性，**从未被任何固件侧数据直接支持过** —— 它们全部是从主机侧报错反推的猜测。**

**⇒ 要真正观测，必须改构建：**

```
CONFIG_BRCMDBG=y
CONFIG_BRCM_TRACING=y
CONFIG_DYNAMIC_DEBUG=y
CONFIG_CFG80211_DEBUGFS=y
CONFIG_MAC80211_DEBUGFS=y
```

**⇒ 打开后才有 `msgbuf_stats`（唯一能看 ring 读写指针的接口）和 `fws_stats`。**

### 1.6 最大嫌疑：内核 #15 把 pcie1 的时钟换成了 `fixed-clock` 桩

**驱动的注释早就警告过这种情形：**

```c
/* drivers/pci/controller/dwc/pci-exynos7420.c:183-188 */
/*
 * 这些时钟必须由驱动正式持有（clk_prepare_enable），不能只靠
 * 直接写 CMU_FSYS1 门寄存器。否则 CCF 账本上 enable_count 为 0，
 * 任何一次 clk_disable_unused() 或兄弟时钟操作都会让 PHY 参考时钟
 * 消失，BCM4358 随即报 "No clock" 并让 PCIe 端点死亡。
 */
```

**而 #15 的改动正是把 pcie1 的时钟换成了桩：**

```dts
fsys1_phy: clock-fsys1-phy {
	compatible = "fixed-clock";           /* ← clk_prepare_enable 是 no-op */
	clock-frequency = <26000000>;
	clock-output-names = "sclk_phy_fsys1"; /* ← 名字骗过了 clk_summary */
};

pcie1: pcie@157b0000 {
	clocks = <&fsys1_aclk200>, <&fsys1_phy>, <&fsys1_phy26m>;
	/*        ↑ fixed-clock   ↑ fixed-clock  ↑ fixed-clock  */
};
```

**⇒ 后果：`clk_summary` 上 `sclk_phy_fsys1` 的 `enable_count` 仍显示 1（fixed-clock 也有计数），**软件账本完全正常**，骗过了包括我在内的所有检查；但**硬件门控位再没有任何 CCF 持有者**，只剩驱动 probe 时直接写 SYSREG 的那一次。**

**⇒ 时间线吻合**：

```
boot -5（内核 #15 之前） → 32 小时稳定
boot -4 起（#15 之后）   → 每次开机十几分钟到一小时失联
```

**⇒ #15 当年换成桩，是为了绕开**时钟 ID 撞号**（`CLK_SCLK_PHY_FSYS1 = 11` 与 `OSCCLK_PHY_CLKOUT_EMBEDDED_COMBO_PHY = 11` 同号）。方向对，但代价是丢掉了 CCF 对硬件门控的管理。**

**⇒ 根治方向**（未实施，需要确认正确 ID 与实测）：
1. 把 pcie1 改回引用**真正的 FSYS1 门控**（需先确认 `&clock_fsys1` 的 ID 空间中 11 到底是哪个时钟）
2. 或在驱动里**显式常开**该门控（比 gates_set 更持久），并加 debugfs 钩子以便失联后自愈
3. 或给 `OSCCLK_PHY_CLKOUT_EMBEDDED_COMBO_PHY` 之外再加一层保护：在 `pcie1` 的 `clk_bulk` 列表里补一个真实的门控时钟引用

---

## 二、IOMMU 重复映射告警（已修复）

### 2.1 现场

```
[1215.325542] ------------[ cut here ]------------
[1215.325551] Trying mapping on 1MiB@0xe2a00000 that is mapped
[1215.325579] WARNING: drivers/iommu/exynos-iommu.c:1362 at exynos_iommu_map+0x98/0x414
[1215.326154] Call trace:
              exynos_iommu_map+0x98/0x414 (P)
              iommu_map_nosync+0x138/0x18c
              iommu_map+0x20/0x64
              exynos_iommu_map_identity+0x90/0xdc
              decon_atomic_enable+0x1d8/0x5d0 [exynosdrm]
              drm_atomic_helper_commit_crtc_enable+0xc4/0xe8
              ...
```

### 2.2 根因

- `lv1set_section()` 的 `lv1ent_section(sent)` 分支（`exynos-iommu.c:1362`，L2 变体在 `:1369`，`alloc_lv2entry` 在 `:1303`）：该 1 MiB L1 项已是 section → WARN + `-EADDRINUSE`
- `exynos_iommu_map_identity()`（`:1278-1296`）**无条件** `iommu_map()` 固定 IOVA==PA 区间，无幂等判断
- `decon_atomic_enable()` 的护栏只有 `ctx->suspended`（`:993`），probe 时初始化 `true`（`:1569`），**每次 `atomic_disable`（`:1112`）都把它放回 `true`** → 每次点屏都重跑一遍 map_identity
- decon 里**没有** `iommu_ready` 一次性标志（全文件无此符号）
- iommu 侧的 `master_ready` 本身是幂等的 —— **整条链上只有 `map_identity` 不幂等**

### 2.3 修复（方案 A）

只改 `drivers/iommu/exynos-iommu.c` 一个函数 `exynos_iommu_map_identity()`（**+72/−7**）：

**逐 1 MiB section 读 LV1 项**：
- `identity` → 跳过
- 被占（section / L2 表）→ `dev_warn_ratelimited` + `-EBUSY`（**绝不覆盖**）
- 真空洞 → 才 `iommu_map()`

**页表是唯一真相，不存影子状态。**

**被否决的两个方案**：
- **A′**（用 `iommu_iova_to_phys()` 判重）：L2 表基址 4K 是洞时会误判 → 又撞 WARN（harness 场景 3b 已证）
- **B**（decon 侧一次性标志）：遇 `drm_iommu_detach/attach` 或 unbind/rebind 后页表重建会失真

**编译验证**：
```
build dir: src/linux-7.4-rc5-g9209-camera-build（= 设备在跑的配置）
drivers/iommu/exynos-iommu.o                CC 通过，W=1 无 warning
drivers/gpu/drm/exynos/exynos7_decon.o      CC [M] 通过，W=1 无 warning
checkpatch.pl --strict: 0 errors / 0 checks
```

### 2.4 ⚠️ 顺带发现的更严重问题（未修，建议排期）

**真机 `VIDW_BUF_START0 = 0xfe000000`，而 identity 实际映射的是 `0xe2a00000..0xe3a00000`（16 MiB，来自 `/chosen`）—— 两者完全不相交。**

**⇒ 今天不 fault，只因为首个 plane commit 之前那个窗口没在扫（dmesg 里 23 条 `IOMMU:` 记录无任何 fault）。**

**⇒ 一旦去掉 `clear_channels` 或 i80 触发时序变化，就会出现**不可恢复的取数 fault**。**

**⇒ 正确做法：attach 时用 `iova_reserve_pfn` 把 identity 段从 dma-iommu 分配器里挖掉，并在 `decon_atomic_enable` 里按实际 framebuffer 地址映射（而不是 `/chosen` 里的地址）。**

---

## 三、基带"反复重启"是误判；Volte 崩溃的真因是 SIM 不可见

### 3.1 modem 一次都没重启

**我最初的误判来自日志里这两行的字面意思：**

```
01:23:02 [hsic-companion] EFS Sahara RX RESET_RESP -> EFS sync #13 complete
```

**⇒ 那个 `RESET_RESP` 是 **Sahara 协议层的 `RESET_REQ/RESP` 会话收尾**，跟"基带复位"毫无关系。这就是误判的字面来源。**

**⇒ 真实机制：基带在**运行期**自己发起 EFS 回写（Sahara `mode=2` + `MEM_DEBUG(9)` 把 1 MiB bank 导出到 AP 的 tmpfs），交替 `m9kefs2` / `m9kefs1`。companion 源码里没有任何主动 EFS 请求，日志里每轮都是 `EFS Sahara **RX** HELLO` —— **RX = 基带发起**。**

**六条独立证据**：

| # | 证据 |
|---|---|
| 1 | `/sys/bus/usb/devices/1-2/devnum = 2`，目录 mtime 停在 `00:58:34.508` —— HSIC 设备自 AMSS 枚举后**从未断开/重枚举** |
| 2 | `g9209-modem` **NRestarts = 0**，本 boot 内 `companion active on` 只 1 条（fd 没变过） |
| 3 | 本 boot `g9209-sahara exited` 只 **1** 次、`Serving id=` 12 条（= 刚好一次开机灌 61.5 MB）。若真复位，30 分钟该出现约 16 次完整 Sahara + 每次 250–300 s 冷启动（物理上不可能 106 s 一次） |
| 4 | GPIO：`mdm-status-irq in hi`、`mdm-errfatal-irq in lo` 恒定；`FATAL:` 全程仅 1 条，是**昨天** `MDM2AP_STATUS falling edge IRQ!` —— **那才是真复位的样子**，今天 0 次 |
| 5 | PCIe `0001:01:00.0` 的 `aer_dev_correctable/fatal/nonfatal` **全 0**，link 2.5 GT/s ×1、`runtime_status=active` |
| 6 | 2 秒粒度探测跨过两次回写（01:33:26 `#19`、01:34:33 `#20`）：`qmi=online`、`usbdev=2`、`pci=active` 全程不变 |

**⇒ 而且每次是**真写**不是复制：连续两份 `m9kefs1` dump 差 **1,043,927 / 1,048,576 B**、`m9kefs2` 差 **1,043,958 B**，差异从 `0x200` 载荷起点到末尾，头部 `0x30` cookie `ba0000|b1181549` → `ba0000|bbad1791 49`（低半递增）—— 每次都是重新加密保存。**

**⇒ 周期也不固定**：12-10 段实测 97 → 826 s 不等；今天 102–107 s；手动 `DMS low-power→online` 时压到 67 s，扰动后回 91 s ⇒ **事件驱动 + 周期兜底**。

### 3.2 LTE 注册不上：SIM 完全没被基带看到

```
--uim-get-card-status:  Slot[1] / Slot[2] 均 error: no-atr-received (3)
                        num_apps=0（USIM 应用根本没建）
mmcli -m any:           state: failed
                        failed reason: sim-missing
                        fw: MPSS.BO.2.0.1.c3.5-00221-M9635TAARANAZM…
--nas-get-serving-system: not-registered，CS/PS detached，radio 'none'
--nas-get-system-info:    GSM/WCDMA/LTE 全 none，SIM reject 'unavailable'
--nas-get-signal-strength: RSSI -128 dBm，Network 'none'
--nas-get-cell-location-info: NoNetworkFound    ← 连小区都没驻
--uim-get-slot-status:     QMI NotSupported(94) ← 本基带无热插拔上报
```

**⇒ `g9209-sim-watch.sh`（每 5 s 查一次，只在 `'present'` 时动作）最后一次动作是 `2026-12-10T22:18:54`，之后 3 小时+ **零 present**。**

**⇒ 对照 12-09**：当时槽 2 能读出 `present / num_apps=2`，槽 1 + 联通卡是 `error 10 Maxed_Rx_Break_Err`（能上电、ATR 崩）。今天两槽都 `no-atr`（项目既有结论：**`no-atr` 与空槽同码**），且 `--uim-sim-power-on` 两槽都返回 `QMI Internal`（连供电都不做）⇒ **最符合"没有卡"**。

### 3.3 因果链

```
SIM 缺失（因）
  → LTE 注册不上
  → setup_pdns() 里 _ensure_lte_registered()（g9209-volte.py:873-889，
      30×1.5s = 45s，判据 = NAS 0x0024 reg==1）返回 False
  → g9209-volte.py:962  raise RuntimeError("LTE did not register in time")
  → Restart=on-failure / RestartSec=5 无限重启（实测 NRestarts = 42）
```

**⇒ EFS 回写与两者无因果 —— 铁证：12-10 01:19–01:30 VoLTE 真正常（`LTE registered on PLMN 46011` + `SIP/2.0 200 OK` + 通话建立）期间，EFS 回写照旧发生（01:19:25 / 01:24:28 / 01:29:52）。**

**⇒ 判据代码本身没错，错在它把"没卡"也报成"注册超时"，把排查方向指偏了。**

### 3.4 修复建议

| 优先级 | 内容 |
|---|---|
| **P0**（人工） | 确认卡位/触点（优先放 12-09 能读出的那一槽/那张卡）；**插卡后必须 re-init 基带**（`mmcli -m any --set-power-state-low` → `on`，或整机重启），因为 `--uim-get-slot-status` 是 NotSupported |
| **P1** | `setup_pdns()` 里加 UIM 预检：`qmicli --uim-get-card-status` 无 `'present'` 就 `raise RuntimeError("SIM not detected (UIM no-atr)…")`，把"没卡"和"注册慢"分开；`_ensure_lte_registered` 每 5 次尝试打 NAS 原始状态 |
| **P1** | 防雪崩：`RestartSec=5 → 60`，加 `StartLimitIntervalSec=900` / `StartLimitBurst=5`（放 `[Unit]`；现在 `RestartSec=5` + 单轮 45 s，永远撞不到默认 5 次/10 s 限流，所以无限刷） |
| **P1** | 减少 NV 抖动：`g9209-volte.py:884` 每轮无条件 `--nas-set-system-selection-preference=lte` → 改成先读后写。这会让 EFS 回写从 ~103 s 回到 4–5 分钟一次 |
| **P2** | 观测治理：companion 的 `Synced m9kefsN` 改成 `EFS writeback #N: m9kefsN … (dirty flush, modem→AP)` 并限流，同行附 `STATUS=1 ERRFATAL=0 usbdev=2` —— 以后谁看日志都能一眼排除"modem 重启"；`sim-watch.sh` 5 s → 30 s、无卡时静默 |
| **P3** | 回写目标改成 `efs-sync-backup/`（现在回写文件会成为下一次读取源，自反馈） |

---

## 四、cmdline 的发现与工具化

### 4.1 cmdline 到底存在哪儿

**⇒ 不在 boot image 的 `ANDROID!` 头里，也不在 `boot-images/*.img` 之外 —— 它**直接存在 BOOT 分区**里，来自 uniLoader 的一块配置/诊断区：**

```
BOOT 分区 (/dev/sda8, 29,360,128 字节)
  ├─ offset 0x18800        Image（22,726,664 字节起）
  ├─ offset 0x15D4800      DTB
  └─ offset 0x17D1428  ★ cmdline：346 字节 + 6 字节 NUL 填充 = 可用 352
       前: [diag] ... uniLoader 诊断串
       后: console-size / pmsg-size / ftrace-size / pmsg / prevlog（ramoops 参数）
```

**⇒ 已验证 `/proc/cmdline` 与 BOOT 分区里这段**完全一致** ⇒ 确认 uniLoader 就是读这里，不是 `setcmd` 运行时覆盖。**

### 4.2 工具：`tools/g9209-cmdline-edit.sh`

```bash
g9209-cmdline-edit.sh show                  # 只读：定位 + 显示 + 与 /proc/cmdline 对比
g9209-cmdline-edit.sh set "<新 cmdline>"     # 写入（强制备份 + 回读校验 + 自动回滚）
g9209-cmdline-edit.sh set-preset soak        # 预设：见下
g9209-cmdline-edit.sh restore <备份>         # 回滚
g9209-cmdline-edit.sh list-backups
```

**安全设计**：改前 `dd` 备份整个 BOOT 并做 sha256 双向校验；写入后回读比对，不一致自动从备份恢复；备份存 `/root/boot-cmdline-backups/`。

### 4.3 `set-preset soak` 的实际变换

可用空间只有 352 字节（原 346），**必须等价替换**：

| 原 | 新 | 净变化 |
|---|---|---|
| `loglevel=4` | `loglevel=8` | 0（同长度）|
| `panic_print=0x1f` | **删除** | −16（内核已标记弃用，它自己打印了提示）|
| （无）| `log_buf_len=4M` | +16 |
| `nokaslr` | **保留** | 0 |

**⇒ 结果 344 字节，余 8 字节。已实测应用并通过回读校验。**

**⇒ 关于 `nokaslr`（重要更正）**：`CONFIG_RANDOMIZE_BASE is not set`，内核自己打印 `Unknown kernel command line parameters "nokaslr"`，日志里也没有 `Kernel Offset:` 行 —— **它是惰性参数，与本问题无关。**
**⇒ 本仓库 `docs/` 里"`nokaslr` 导致 `Attempted to kill init`"的归因是 6.x + `rodata=off` 时期的结论，对当前构建不成立。已在文档中更正。**

### 4.4 另一个更正：`loglevel` 不过滤 ring buffer

**⇒ 之前以为 `loglevel=4` 让 dmesg 丢日志。**错。**
`loglevel` 只影响 console 输出；ring buffer 记录全部级别。早期日志丢失的真因是 **`CONFIG_LOG_BUF_SHIFT=17` = 128 KiB 回卷** —— 本次修复前 dmesg 首行是 `[531.48]`，就是回卷的铁证。

**⇒ 所以正确的修法是加 `log_buf_len=4M`，而不是提高 `loglevel`（虽然两个都做了，但起决定作用的是前者）。**

---

## 五、已实施的修复与验证

### 5.1 cmdline（已刷入，已验证）

```
console=tty0 loglevel=8 panic=10 clocksource=arch_sys_counter
rcu_cpu_stall_suppress=1 rcupdate.rcu_cpu_stall_suppress=1
systemd.log_level=warning systemd.log_target=kmsg systemd.log_color=0
systemd.show_status=0 clk_ignore_unused pd_ignore_unused
deferred_probe_timeout=0 rodata=off keep_bootcon mitigations=off
nokaslr kpti=off log_buf_len=4M
```

**⇒ 备份：`/root/boot-cmdline-backups/BOOT-20261211-013828.img`（sha256 `de3b8449c4bf019e…`，29,360,128 字节）**

**⇒ 重启后验证：**
```
内核: 7.4.0-rc5-dirty-camera
cmdline: 已生效（含 log_buf_len=4M）
dmesg: 930 行，最早 [0.000000] Booti     ← 修复前最早只有 [531s]
WiFi: wlp1s0 up, carrier=1, NM=100, IP 192.168.5.34
msgbuf timeout: 0    scan error: 0
UFS: /dev/sda20 可写
```

### 5.2 IOMMU 修复（源码已改，未编译刷入）

**⇒ 修复**已经写进源码树** `src/g9209-inst/drivers/iommu/exynos-iommu.c`：
```c
int exynos_iommu_map_identity(struct device *master, phys_addr_t phys, size_t size)
{
	...
	unsigned int mapped = 0, skipped = 0;
	/* Map one hardware section at a time so that a range which is already
	 * (partially) mapped can be completed instead of failing as a whole. */
```
特征串核对：`skipped` 4 处、`mapped=` 1 处、`idempotent` 1 处、`EBUSY` 2 处、`EADDRINUSE` 7 处。

`docs/IOMMU重复映射修复-20261211.patch` 是**改动记录**（+64/−6），
对当前源树 `patch --dry-run` 会失败 —— 因为**已经应用了**，属良性。

**⇒ 未在本轮编译刷入** —— 需要重编内核，会引入新变量，干扰 WiFi 稳定性判定。
等 WiFi 结论出来后单独上；下次任何内核构建都会自动包含这个修复。

### 5.3 工具

| 文件 | 作用 |
|---|---|
| `tools/g9209-cmdline-edit.sh` | 安全改 cmdline（备份 / 校验 / 自动回滚） |
| `tools/g9209-wifi-soak.sh` | 浸泡测试：采样 carrier/NM/IP/信号/rx-tx/msgbuf/scan_err/dwc3，自动判掉线并出报告 |

---

## 六、2 小时浸泡测试

**⇒ 起点：2026-12-11 01:38:36（设备本地）／2026-12-10 17:38（UTC）
**⇒ 终点：03:38:36 ／ 19:38（UTC）
**⇒ 采样：设备侧 30 s、本地侧 60 s（双信源）

### 6.1 判据

```
必须全部满足：
  · carrier 全程 = 1，无 1→0 跳变
  · NetworkManager 状态全程 = 100 (activated)
  · 全程持有 IPv4
  · msgbuf_query_dcmd 超时计数零增长
  · scan error (-5) 计数零增长
```

### 6.2 结果

**⇒ 浸泡进行中，以下为**截至 69 分钟**的中间数据（最终值在 §6.3 更新）。**

| 指标 | 起点（t=30s） | 截至 69 分钟 | 判定 |
|---|---|---|---|
| `carrier` | 1 | 1 | ✅ 全程 1，**1→非1 跳变 0 次** |
| NetworkManager 状态 | 100 (activated) | 100 (activated) | ✅ **0 / 136 个样本离开 100** |
| IPv4 | 192.168.5.34 | 192.168.5.34 | ✅ 全程持有 |
| `msgbuf_query_dcmd: Timeout` | 0 | **0** | ✅ **零增长** —— 修复前每 2 秒一条 |
| `scan error (-5)` | 0 | **0** | ✅ **零增长** —— 修复前 46+ 条 |
| `dwc3_err` | 0 | 0 | ✅ |
| `D3cold` / `LINK_DOWN` | — | 0 / 0 | ✅（日志里 3 条 "D3cold" 是 PME 能力声明，非错误）|
| 实际流量（rx / tx） | 18,303 / 25,163 B | **1,155,518 / 1,054,897 B** | ✅ 增长 +1.08 MB / +0.98 MB，不是"假连接" |
| 信号强度 | −64 dBm | −59 dBm（范围 −65…−52，均值 −60） | ✅ 有波动但链路稳 |
| 掉线事件 | 0 | **0** | ✅ |

**⇒ 与历史失败点对照（全部越过）：**

| 历史失败点 | 本次 |
|---|---|
| 965.5 s（16 分） | ✅ 越过 |
| 1,933.7 s（32 分） | ✅ 越过 |
| 3,157.7 s（53 分） | ✅ 越过 |
| 3,428.3 s（57 分） | ✅ 越过（已多跑 12 分钟） |

**⇒ 中间结论：本次修复（`log_buf_len=4M` + `loglevel=8`，**不改 DTS、不换内核**）已明显优于 #15 之后的全部四次失败。**

> ⚠️ 但要注意：这**不能证明已根治**。历史上 boot -5 也跑过 32 小时。
> 本次修复的主要贡献是**让观测通道可用**（dmesg 从 1921 行 → 从 `[0.000000]` 开始的完整日志），
> 使下次失联时能拿到真凭据。真正的根治（pcie1 时钟桩问题）仍在 §八 的待办里。

### 6.3 最终结果：**PASS**

设备侧脚本自己生成的判定（`/var/log/g9209-wifi-soak/summary-20261211-013837.txt`）：

```
═══ G9209 WiFi 浸泡测试结果 ═══
开始:     2026-12-11 01:38:37
结束:     2026-12-11 03:38:44
实际时长: 7207s（目标 7200s）
采样次数: 238（间隔 30s）
掉线事件: 0 次
msgbuf 超时: 0 → 0   （增量 0）
scan 错误:   0 → 0   （增量 0）

结论: ✅ PASS —— 全程零掉线，无固件失步
VERDICT=PASS
```

**独立复算**（主 agent 在本地用原始日志重新统计，不采信脚本自报）：

| 指标 | 起点 01:38:37 | 终点 03:38:14 | 判定 |
|---|---|---|---|
| 样本数 | — | **238**（间隔 30 s） | ✅ 采样完整 |
| `carrier` | 1 | 1 | ✅ **1→非1 跳变 0 次** |
| NetworkManager | 100 | 100 | ✅ **0 / 238 个样本离开 100** |
| IPv4 | 192.168.5.34 | 192.168.5.34 | ✅ **238 / 238 持有** |
| `msgbuf_query_dcmd: Timeout` | 0 | **0** | ✅ **增量 0** |
| `scan error (-5)` | 0 | **0** | ✅ **增量 0** |
| `dwc3_err` | 0 | 0 | ✅ |
| rx | 18,303 B | **1,854,348 B** | ✅ +1,836,045 B（1.75 MB）|
| tx | 25,163 B | **1,781,243 B** | ✅ +1,756,080 B（1.67 MB）|
| 信号 | −64 dBm | −60 dBm | 范围 −65…−52，均值 −60 |

**⇒ 实际时长 7,207 秒（120 分 7 秒），超过目标 7 秒。**

### 6.4 这个 PASS 证明了什么、没证明什么

**证明了：**

1. **观测通道已经可用** —— dmesg 从 1921 行、首行 `[531.48]`，变成完整启动日志（首行 `[0.000000] Booti`）。
   下次失联时不会再有"证据被缓冲冲掉"的困境。
2. **本次运行连续 2 小时零掉线**，明显优于 #15 之后的全部四次失败（965.5 / 1933.7 / 3157.7 / 3428.3 秒），
   也优于"16 分钟"这个最初（错误）的猜测。
3. **链路是真的在用**：rx/tx 各涨 1.7 MB，不是"carrier=1 但没流量"的假连接。

**没有证明：**

1. **没有证明已根治。** 历史 boot -5 也跑过 32 小时（115,849 秒）然后才开始失败；
   2 小时的样本量不足以排除长周期故障。
2. **本次改动（`log_buf_len` + `loglevel`）本质是"让观测可用"，不是修复 PCIe0 寄存器域失联的根因。**
   WiFi 这次能稳 2 小时，很可能是因为**这次开机还没触发那个未知诱因**，
   而不是因为改了 cmdline。
3. **最大嫌疑仍在**：内核 #15 把 pcie1 的时钟从真正的 FSYS1 门控换成了 `fixed-clock` 桩
   （§1.6）。这个必须单独验证。

**⇒ 所以：真正要盯的指标不是"这次跑了几小时"，而是"下次失联时能不能拿到完整的
ramoops + 固件侧数据"。** `log_buf_len=4M` 就是为这个准备的。

---

## 七、对既有文档的更正（知识库自我修正）

| 位置 | 原结论 | 更正 |
|---|---|---|
| `docs/WiFi第二次故障-B型固件挂死与自动恢复-20261117.md` | "unbind/bind 可恢复 B 型" | **错。** 实测 unbind 后端点进 D3cold 出不来（`Unable to change power state from D3cold to D0`），设备永久丢失 |
| `docs/WiFi第五型-固件失步叠加看门狗缺陷与共享时钟事故-20261210.md` | "固件 MSGBUF 失步" | **未经验证。** 本机构建 `CONFIG_BRCMDBG=n`，从来不存在固件侧观测通道，该定性是从主机侧报错反推的猜测。且"每 2 秒一条"是 `MSGBUF_IOCTL_RESP_TIMEOUT=2000ms`，不是故障周期 |
| `docs/CMU_FSYS1共享时钟-UFS蹭PCIe时钟导致的根分区只读事故-20261210.md` §一~九 | "UFS 蹭 PCIe 的 `sclk_phy_fsys1`" | **错。** 真实根因是该文档 §十 记录的三处叠加（DTS 时钟 ID 撞号 + 门控掩码混入 UFS BTS 位 + MSI 排空读错寄存器） |
| 本仓库 `README.md` 曾写 | "`nokaslr` 会打死 PID 1" | **对当前构建不成立。** `CONFIG_RANDOMIZE_BASE is not set`，内核把它当未知参数忽略 |
| `g9209-wifi-pcie-tune.sh` | 调 `IRQ 47` 亲和性 | **对象错了。** brcmf 用 **IRQ 58（MSI）**，47 只是 GIC 父中断。改 47 对 WiFi 无影响（无害但无用）|
| 本报告 §三 之前的判断 | "modem 每 106 秒重启" | **错。** 那是基带自己运行期 EFS 回写，`RESET_RESP` 是 Sahara 会话收尾 |

---

## 八、剩余工作

| # | 事项 | 状态 |
|---|---|---|
| 1 | **PCIe0 寄存器域失联的根治** | 🔴 最大嫌疑：内核 #15 把 pcie1 时钟换成 `fixed-clock` 桩（丢掉 CCM 对硬件门控的管理）。下一步：确认 `&clock_fsys1` 的 ID 空间，把 pcie1 改回真门控；或在驱动里显式常开门控 + 加 debugfs 自愈钩子 |
| 2 | 打开固件侧观测通道 | 🟡 `CONFIG_BRCMDBG=y` + `CONFIG_BRCM_TRACING=y` + `CONFIG_DYNAMIC_DEBUG=y` + `CONFIG_CFG80211_DEBUGFS=y` + `CONFIG_MAC80211_DEBUGFS=y`；ramoops 从 512 KiB 扩到 2 MiB |
| 3 | 刷入 IOMMU 修复 | 🟡 补丁已就绪、编译干净，等 WiFi 结论后单独上 |
| 4 | `VIDW_BUF_START0`(0xfe000000) 与 identity 段(0xe2a00000) 不相交 | 🔴 结构性隐患，今天不 fault 只是侥幸 |
| 5 | SIM / volte | 🟡 P0 需人工确认卡槽；P1-P3 代码改建议已给 |
| 6 | `wifi-recover` 与调优脚本改用 IRQ 58 | 🟢 顺手改 |
