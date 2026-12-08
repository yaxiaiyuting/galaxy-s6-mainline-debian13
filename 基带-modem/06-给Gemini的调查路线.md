# 给 Gemini 的调查路线

**目标读者：接手基带工作的 Gemini。假设你没有任何本项目的上下文。**

---

## §0 先拿到 vendor 内核源码（**第一件事**）

本仓库只有 **diff**，没有 vendor 内核的完整源文件。你要改的每一行都需要看到原始实现。

```
LOS20 的 kernel 仓库:
  https://github.com/LineageOS/android_kernel_samsung_universal7420
  （分支：lineage-20 或 lineage-20.0）

本机的 LOS20 工作记录（含修改前后的 diff 和 manifest）:
  /home/duanjb666/deepseek/.scratch/disk-cleanup-20261102/los20-work-preserved/
    patches/kernel_samsung_universal7420_.diff    ← 已抽取为 evidence/
    pinned/manifest.xml                            ← 当时的仓库版本
    pinned/local_manifests/

⇒ 建议：git clone 那个仓库到 lineage-20 分支，然后
  git apply 我们抽出的 hunk 之前的原始状态，就能看到 vendor 的完整实现。
```

**需要重点看的 vendor 路径（3.10）：**
```
drivers/esoc/                ESOC 框架（上下电、boot 状态机）
drivers/mhi/                 MHI 协议栈 + msm_rmnet_mhi
drivers/misc/modem_if/       三星的 modem IPC 封装（如果存在）
drivers/pci/host/pci-exynos.c   ch0 支持
drivers/usb/misc/ks_bridge.c    HSIC 桥接
arch/arm64/mach-exynos/subsystem_restart.c
arch/arm64/boot/dts/exynos/exynos7420-zero_common.dtsi   ← modem/CP 的 DTS 节点（关键！）
```

**⇒ 尤其要看 vendor DTS 里 modem 节点的完整定义**（GPIO 表、reg 范围、中断），
   这是我们 `05-设备实测数据.md` 里缺的部分。

---

## §1 第一阶段：让 pcie0 建立链路（**最小可验证目标**）

**不要碰 MHI，不要碰固件。只做这一件事：`lspci` 能看到 Qualcomm 设备。**

### 1.1 从 vendor DTS 抄 modem/pcie0 节点

```
在 vendor 的 exynos7420-zero_common.dtsi 里找：
  - pcie0 节点（地址 0x10ee0000）
  - 它引用的 GPIO（PERST、WL_EN 之类的对应物）
  - clock / power-domain 引用
  - ranges（BAR 窗口）
  - interrupts（注意 cp2ap_wake 的坑，见 04）

⇒ 抄到我们的 arch/arm64/boot/dts/exynos/exynos7420-zeroflte.dts
```

### 1.2 给 pci-exynos7420.c 加 ch0 支持

我们现有的驱动只服务 pcie1。需要：
```
- 支持第二个实例（ch0），或者按 ch_num 区分
- 地址表里加 ch0 的那组 reg
- **关键：clocks 属性同样要加**（照 pcie1 的样，见 docs/WiFi掉线根治-...md）
- **关键：不要一上来就注册 cp2ap_wake 中断**（见 04 第 2 条）
```

### 1.3 验证

```bash
lspci                                   # 应该出现 Qualcomm 设备（vendor:device 待查）
lspci -vv -s <BDF> | head -40           # 看 BAR 是否分配成功
cat /sys/bus/pci/devices/<BDF>/config | od -A x -t x1 | head  # 读 config space
```

**成功判据：`lspci` 能看到设备，且 BAR0 不是 0。**

**⇒ 如果 lspci 看不到：问题在 PHY / PERST / 时钟，回到 WiFi 的调试经验
   （`docs/WiFi掉线根治-时钟与MSI双修复-20261110.md` 里的 LTSSM 排查法）。**

---

## §2 第二阶段：搞清 flashless boot 的协议

**这是最没文档的部分。建议：**

### 2.1 静态阅读 vendor 的 flashless boot 实现

```
找这些关键词：
  "flashless"  / "img_dl" / "image download" / "SBL" / "MBA" / "PBL"
  esoc_dev.c 里的 ESOC_BOOT_* ioctl 和状态机
  mhi_uci.c 的 channel 使用（固件下载通常走专门的 channel）
```

### 2.2 用 HSIC 侧的抓包验证顺序

```
HSIC 是 USB 类接口 —— 如果能在 vendor 内核里加 usbmon，
或者用逻辑分析仪抓 D+/D-，可以看到：
  主机发了哪些请求、modem 回了什么、每个镜像传输的时序
```

### 2.3 先只灌 sbl1.mbn

```
不要一上来灌 56 MB 的 qdsp6sw.mbn。
先验证 sbl1（182 KB）能不能成功灌入并让 PBL 接受。
成功判据：modem 有响应（某个 GPIO 变化 / HSIC 上有新数据）
```

---

## §3 第三阶段：MHI 协议栈

```
建议直接参考 mainline 的 drivers/bus/mhi/（语义相通），
但绑定层要自己写（mainline 那个绑 Qualcomm 内置 modem 的 BAM/DMA）。

需要的组件：
  - MHI 控制器（doorbell / ring 管理）
  - channel 配置（哪些 channel 用于什么）
  - 状态机（POWER_ON → READY → M0 → M1/M2/M3）
  - SSR（modem crash 恢复）
```

**参考顺序：`drivers/bus/mhi/host/` → 对比 vendor 的 `drivers/mhi/mhi_*.c` → 找出差异**

---

## §4 第四阶段：用户态

```
Debian:
  apt install modemmanager libqmi-utils
  mmcli -L           # 列 modem
  qmicli -d /dev/... --dms-get-ids

前提：MHI 暴露一个字符设备（vendor 的 uci 就是这个）
```

---

## §5 每阶段的验证清单

| 阶段 | 成功判据 | 失败时的第一嫌疑 |
|---|---|---|
| pcie0 链路 | `lspci` 看到 Qualcomm 设备 | 时钟没持有 / PERST 时序 / ranges 写错 |
| ESOC 上电 | modem 的某个 GPIO 有变化 | GPIO 表抄错 / 极性反了 |
| PBL 握手 | HSIC 上有数据交互 | **cp2ap_wake 中断被提前注册**（见 04） |
| sbl1 灌入 | PBL 接受并返回成功 | 镜像格式 / 认证流程 |
| 完整 boot | modem 发 hello packet | **超时设置 < 900s**（见 04） |
| MHI 就绪 | channel 状态到 M0 | ring 大小 / doorbell 地址 |
| QMI | `qmicli` 能拿到设备信息 | channel 映射错 |

---

## §6 绝对要先读的东西

```
04-关键坑与已知问题.md   ← 不读这个会浪费至少一周
03-vendor改动清单.md     ← 21 个文件的改动，每一条都是经验
02-硬件与协议链.md       ← 协议链全貌
```

---

## §7 已知的资料矛盾（需要你核实）

| 位置 | 说法 A | 说法 B | 建议 |
|---|---|---|---|
| pcie0 地址 | `docs/WiFi移植-20261019.md:357` 写 **0x155C0000** | vendor diff 写 **0x10ee0000** | 以 vendor 代码为准；0x155C0000 可能是 PMU 寄存器而非 PCIe 控制器 |
| modem IPC 机制 | `docs/可行性研究-...md` 说三星私有 `shmem/mailbox` | vendor 实际用 **Qualcomm MHI + ESOC** | 以 `03-vendor改动清单.md` 为准（有代码为证） |

---

## §8 最后：这个活的真实量级

```
第 1 阶段（pcie0 链路）      1~2 周（有 WiFi 经验可复用）
第 2 阶段（flashless boot）  3~6 周（最不确定，可能更久）
第 3 阶段（MHI）             3~6 周
第 4 阶段（用户态）          1 周

⇒ 总计 2~4 个月，且第 2 阶段有失败风险（协议没文档）。
⇒ 建议：每个阶段都设"放弃点"，不要一口气投入。
```

**⇒ 如果目标只是"能收发短信"，可能还有捷径：**
```
某些 MDM 芯片支持 AT 命令走 HSIC 的串口模式（不走 MHI）。
如果 MDM9635 支持，可以跳过整个 MHI + flashless boot。
⇒ **值得优先验证**：查 MDM9635 数据手册 / vendor 代码里有没有 AT 通道。
```
