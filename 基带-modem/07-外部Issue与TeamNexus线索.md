# 外部 Issue #1 与 TeamNexus 线索（2026-12-08）

**来源：** <https://github.com/yaxiaiyuting/g9209-mdm9635/issues/1>
**作者：** `utmux`，2026-10-07
**我的回复：** 已发布，见 <https://github.com/yaxiaiyuting/g9209-mdm9635/issues/1#issuecomment-7525724339>
**本地仓库副本：** `/home/duanjb666/g9209-mdm9635`（53 文件，872 KB，HEAD `2b47b84`）

---

## 一、Issue 说了什么

### 1.1 核心结论

> "TeamNexus 其实没有彻底解决 Qualcomm modem，但确实已经把当前这个 **PCIe/MHI 之前的阶段跨过去了**。"

他们走到了：
```
MDM9x35 → HSIC/PCIe → MHI → RMNET/QMI → RILD → QMAP 初始化
```
然后卡在：
```
Failed to init qmap interface
Failed to set LLP mode to interface(rmnet0)
```

### 1.2 他们列的做法

```
1. 使用真正的 MDM9x35 DTS
2. 开启完整的 Qualcomm modem kernel config
3. 启用 ESOC + HSIC + MHI + RMNET + QMI
4. 启动 mdm_helper / qmuxd
5. 加载 Qualcomm libqmi* / librmnetctl / libsec-ril
6. 最后让 rild 跑起来
```

### 1.3 推荐的仓库（**已核实全部存在**）

| 仓库 | 最后推送 | stars | 用途 |
|---|---|---|---|
| `TeamNexus/android_kernel_samsung_exynos7420` | 2019-10-04 | 13 | ★ **内核改动（PCIe/MHI/ESOC）** |
| `TeamNexus/android_device_samsung_zero-common` | 2019-09-17 | 10 | 设备树 / 通用配置 |
| `TeamNexus/android_device_samsung_zerofltespr` | 2018-09-07 | 1 | G920P 设备配置 |
| `TeamNexus/android_vendor_samsung_zero-spr` | 2018-08-06 | 1 | 用户态 blob |

**⇒ 内核仓库默认分支 `nx-9.0`，共 20+ 分支。
  ★★ **`nx-8.1-new-3.10.108` 与 LOS20 用的 3.10.108 是同一基线，最该对比这个。** **

### 1.4 最关键的技术建议

> "目前 AMSS 已经能够启动，所以可以尝试在 `MDM2AP_STATUS=high` 之后**重新触发 Exynos PCIe0 的 bring-up**，
> **而不只是做普通的 PCI bus rescan**。
> TeamNexus 的内核中已经有现成的 `exynos_pcie_poweron(0)`；
> 这条路径会重新完成 PCIe PHY、PERST、LTSSM、link training 和 PCI scan。"

并建议：
```
① 先做 sysfs/debug 入口，手动调用 exynos_pcie_poweron(0)
② 验证：0000:01:00.0  vendor=17cb  device=0300  driver=mhi  +  rmnet_mhi0
③ 再自动化：
     MDM2AP_STATUS = high
       → schedule_work()
       → exynos_pcie_poweron(0)
       → 17cb:0300
       → mhi
       → rmnet_mhi0
④ 之后才往 QMI/RIL 推进
```

### 1.5 作者的提醒（诚实的地方）

```
"G920P 和 G9209 的运营商配置、EFS/NV、双卡和 RIL blob 不一定完全一致，
 所以 TeamNexus 更适合拿来参考整体架构，用户态 blob 最好还是用 G9209 原厂的。"
```

---

## 二、我们的评估

### 2.1 ✅ 有用的部分（**决定性的**）

| # | 内容 | 为什么关键 |
|---|---|---|
| **1** | **`rescan` 不够，要 `exynos_pcie_poweron(0)`** | 我们补丁注释里写的是"rescan / 重新 bind"，**这是错的**：链路没 train 成功时 rescan 什么也发现不了。必须重做 PHY/PERST/LTSSM |
| **2** | 指向 TeamNexus 的具体仓库与分支 | 已核实存在，且 `nx-8.1-new-3.10.108` 与我们同基线 |
| **3** | 验证判据 `17cb:0300 + driver=mhi + rmnet_mhi0` | 与我们 root 后实测的原厂形态**完全一致** |
| **4** | 自动化路径 `MDM2AP_STATUS high → poweron` | 我们文档里只写了"方案 A/B"，没定具体触发点 |
| **5** | TeamNexus 卡在 QMAP（比我们靠后） | 证明 PCIe/MHI 这关**确实可以过** |

### 2.2 ⚠️ 要保留的部分

| 内容 | 我们的处理 |
|---|---|
| 用户态 blob（libsec-ril 等） | 用 G9209 原厂的（我们留着原厂 system 镜像） |
| G920P 的 DTS / 运营商配置 | 不照抄，只用其结构做参考 |
| TeamNexus 的 QMAP 卡点 | 我们可能遇到不同的卡点，别预设 |

### 2.3 ❓ 需要核实的（已写进回复提问）

1. TeamNexus 的 `exynos_pcie_poweron(0)` 具体分支/commit
2. pcie0 地址到底是 `155C0000`（原厂 DTB 反编译）还是 `10ee0000`（LOS20 补丁 sysfs 路径）
3. TeamNexus 卡在 QMAP 时 `rmnet_mhi0` 是否 UP

---

## 三、★ TeamNexus 代码定位（已下载到 evidence/）

```
evidence/ref-TeamNexus-pci-exynos.c      ← 从 nx-8.1-new-3.10.108 拉的
                                            drivers/pci/host/pci-exynos.c
                                            58,002 字节 / 2,072 行
```

### 3.1 `exynos_pcie_poweron()` 的完整序列（第 1313 行起）

```c
int exynos_pcie_poweron(int ch_num)
{
	struct pcie_port *pp = &g_pcie[ch_num].pp;
	...
	if (exynos_pcie->state == STATE_LINK_DOWN ||
	    (ch_num == 0 && exynos_pcie->state == STATE_LINK_DOWN_TRY)) {

		/* ① 7420 的 ch0 特有：先拉低 PERST 并等 15ms */
		if (soc_is_exynos7420() && exynos_pcie->ch_num == 0) {
			gpio_set_value(exynos_pcie->perst_gpio, 0);
			msleep(15);
		}

		/* ② 时钟 */
		exynos_pcie_clock_enable(pp, 1);
		exynos_pcie_ref_clock_enable(pp, 1);

		/* ③ PMU：PHY control */
		writel(1, exynos_pcie->pmu_base + PCIE_PHY_CONTROL);

		/* ④ 7420 特有：清 PHY all-power-down */
		if (soc_is_exynos7420()) {
			writel(readl(phy_base + 0x15*4) & ~(0xf << 3), phy_base + 0x15*4);
			writel(0x0, phy_base + 0x4E*4);
			writel(0x0, phy_base + 0x4F*4);
		}

		exynos_pcie->state = STATE_LINK_UP_TRY;

		/* ⑤ 首次还注册 cpuidle notifier + 建工作队列 */
		...

		/* ⑥ ★ LTSSM 建链 */
		if (exynos_pcie_establish_link(pp)) {
			dev_err(pp->dev, "pcie link up fail\n");
			goto wq_fail;
		}
		exynos_pcie->state = STATE_LINK_UP;

		/* ⑦ ★ PCI 枚举 */
		dw_pcie_scan(pp);

		/* ⑧ 读 vendor/device id 做确认 */
		exynos_pcie_rd_own_conf(pp, PCI_VENDOR_ID, 4, &val);
		...
	}
}
EXPORT_SYMBOL(exynos_pcie_poweron);
```

**⇒ 这就是我们需要复刻的完整序列。逐条对照我们的 `pci-exynos7420.c` 就能看出缺什么。**

### 3.2 ★★ 三个可直接调用的 EXPORT API

```c
int  exynos_pcie_poweron(int ch_num);          EXPORT_SYMBOL
void exynos_pcie_poweroff(int ch_num);         EXPORT_SYMBOL
int  exynos_pcie_pm_suspend(int ch_num);       EXPORT_SYMBOL   ← 内部会 send_pme_turn_off + poweroff
int  exynos_pcie_pm_resume(int ch_num);        EXPORT_SYMBOL   ← 就是 return exynos_pcie_poweron(ch_num)
```

**⇒ 🔑 `exynos_pcie_pm_resume(0)` 是**最合适的自动化入口**：
   别的模块（比如 ESOC）在 modem ready 之后直接调它就能建链。**

### 3.3 ★★ ch0 的 link down 与 ESOC 是**双向耦合**的（第 478-498 行）

```c
if (soc_is_exynos7420()) {
	if (exynos_pcie->ch_num == 0) {
		exynos_pcie_notify_callback(pp, EXYNOS_PCIE_EVENT_LINKDOWN);
#ifdef CONFIG_ESOC
		if (mdm_get_fatal_status()) {
			dev_info(pp->dev, "PCIe: mdm has fatal status\n");
		} else {
			dev_info(pp->dev, "PCIe: link is downed, force cp crash\n");
			set_ap2mdm_errfatal();     /* ★ 主动把 modem 打成 fatal，让 ESOC 走恢复 */
		}
#endif
	}
}
```

**⇒ 这个设计极其重要：**
```
PCIe link down  →  set_ap2mdm_errfatal()  →  modem fatal  →  ESOC 恢复流程
```
**⇒ 所以 ch0 的 PCIe 代码**不能独立于 ESOC 调试** —— 两者必须一起做。**

### 3.4 ch1（WiFi）的处理（第 490-497 行）

```c
} else if (exynos_pcie->ch_num == 1) {
#ifdef CONFIG_PCI_EXYNOS_TEST
	exynos_pcie_poweroff(exynos_pcie->ch_num);
	exynos_pcie_poweron(exynos_pcie->ch_num);
#endif
	/* wifi off and on */
	dhd_host_recover_link();
}
```

**⇒ 🔑 注意 `CONFIG_PCI_EXYNOS_TEST` 这个 Kconfig —— 它控制 "poweroff+poweron 热复位" 功能。
   **我们复刻时要记得打开类似的开关。**

### 3.5 sysfs 入口（第 202-220 行）

```c
static ssize_t store_pcie(struct device *dev, ...)
{
	if (enable == 0) {
		/* 下电：PERST low + ELBI 配置 */
		writel(0x1, elbi_base + PCIE_APP_REQ_EXIT_L1);
		writel(0x0, elbi_base + PCIE_APP_REQ_EXIT_L1_MODE);
		gpio_set_value(perst_gpio, 0);
		writel(0x1, elbi_base + PCIE_APP_REQ_EXIT_L1_MODE);
		writel(0x0, elbi_base + PCIE_APP_REQ_EXIT_L1);
	}
#ifdef CONFIG_PCI_EXYNOS_TEST
	else if (enable == 1) {
		gpio_set_value(bt_gpio, 1);       /* ★ 先把 BT/WiFi 的 en 拉高 */
		gpio_set_value(wlan_gpio, 1);
		mdelay(100);                       /* ★ 等 100ms */
		exynos_pcie_poweron(exynos_pcie->ch_num);
	}
#endif
	return count;
}
static DEVICE_ATTR(pcie_sysfs, S_IWUSR|S_IWGRP|S_IRUSR|S_IRGRP, show_pcie, store_pcie);
```

**⇒ 对比我们 LOS20 补丁里的 `enable == 2` 分支：**
```
TeamNexus:  enable == 1 → gpio bt/wlan high + mdelay(100) + poweron
我们的:      enable == 2 → 直接 poweron(0)（针对 ch0/modem）
```
**⇒ 差别：TeamNexus 在 poweron 之前有 GPIO + 100ms 延时。对 ch0 来说，
   可能对应 "给 modem 上电 + 等它稳定"，这个细节不一定适用于 modem（modem 的上电走 ESOC）。**

---

## 四、下一步动作清单（按优先级）

### P0：先手动验证能不能建链

```bash
# 1. 确认我们的 pci-exynos 补丁里有 enable==2 入口
grep -n "enable == 2" drivers/pci/host/pci-exynos.c

# 2. modem 上电到 AMSS 后（mdm is now ready）
gpio_get MDM2AP_STATUS          # 应该是 hi

# 3. 手动触发建链
echo 2 > /sys/bus/platform/devices/10ee0000.pcie0/pcie_sysfs
#    （地址待核实，见 §2.3）

# 4. 验证
lspci -nn | grep -i 17cb         # 应出现 17cb:0300
readlink /sys/bus/pci/devices/0000:01:00.0/driver   # 应指向 mhi
ip link | grep rmnet_mhi0        # 应出现
grep -A3 "mhi" /proc/iomem       # ★ 确认资源落在 iATU 窗口 0x18011000-0x1bfffffe 内
```

### P1：修好 rescan → poweron

```
把我们的注释和实现从 "rescan / rebind" 改成 "exynos_pcie_poweron(0)"。
参考 evidence/ref-TeamNexus-pci-exynos.c 第 1313 行起的完整序列。
注意 7420 ch0 特有部分：
  · PERST low + msleep(15)
  · PMU PCIE_PHY_CONTROL
  · PHY 寄存器 0x15*4 / 0x4E*4 / 0x4F*4
```

### P2：自动化

```
在 ESOC 检测到 MDM2AP_STATUS=hi 后：
  schedule_work(...) → exynos_pcie_pm_resume(0)     ← 用这个 EXPORT，别自己写
```

### P3：补上 link down → ESOC 的耦合

```
参考第 478-498 行：
  link down && !mdm_fatal → set_ap2mdm_errfatal()
```

---

## 五、待核实（已写进 Issue 回复）

| # | 问题 | 影响 |
|---|---|---|
| 1 | TeamNexus 的 `exynos_pcie_poweron` 具体 commit/分支 | 我们已定位到 `nx-8.1-new-3.10.108`，但要确认是否最新 |
| 2 | pcie0 = `155C0000` 还是 `10ee0000`？ | 直接影响 sysfs 路径和 DTS 节点 |
| 3 | TeamNexus 卡 QMAP 时 `rmnet_mhi0` 是否 UP | 判断他们是否真的验证了 MHI 数据通路 |

---

## 六、另外一个我们自己发现的坑（与 Issue 无关，但同样致命）

从 LOS20 的 pci-exynos 补丁注释里挖到的：

> "k63 曾经优先用 PCI 核心分配的地址（`/proc/iomem` 里的 `0x01000000-0x01000fff : mhi`），
> **那是错的**：本板 DTB 给 pcie0 的 outbound 窗口是 **`0x18011000-0x1bfffffe`**，
> DWC 的 iATU 只会把这一段 CPU 地址翻译成 PCIe 事务；
> PCI 核心由于枚举顺序问题把资源分到了窗口外的 `0x01000000`，
> 那个地址**根本到不了**！"

**⇒ 含义：即使 `17cb:0300` 出现、`mhi` 绑上，如果 MHI 的 MMIO 资源落在窗口外，
   寄存器读写依然会失败（表现为全 0 / 超时 / MHI 状态机卡死）。**

**⇒ P0 的验证步骤里已经把 `grep -A3 mhi /proc/iomem` 加进去了。**
