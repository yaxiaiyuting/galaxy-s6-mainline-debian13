# vendor 改动清单（LOS20 时代，最有价值的参考）

来源：`/home/duanjb666/deepseek/.scratch/disk-cleanup-20261102/los20-work-preserved/patches/kernel_samsung_universal7420_.diff`
抽取结果：`evidence/vendor-kernel-modem-hunks.diff`（1689 行，涉及 21 个文件）

**⇒ 这份 diff 是 LOS20 团队为了在这台机器上跑通 modem 而改的 vendor 内核（3.10）。
我们抽取了其中所有与 modem/esoc/mhi 相关的 hunk，是复刻工作的第一手参考。**

---

## 按文件分类

### A. MHI 协议栈（9 个文件）

| 文件 | hunks | 作用 |
|---|---|---|
| `drivers/mhi/mhi_main.c` | 3 | 初始化、channel 管理 |
| `drivers/mhi/mhi_states.c` | 5 | ★ 状态机（POWER_ON/READY/M0/M1/M2/M3） |
| `drivers/mhi/mhi_pm.c` | 3 | 电源管理、wake |
| `drivers/mhi/mhi_ssr.c` | 2 | 子系统重启（crash 恢复） |
| `drivers/mhi/mhi_sys.c` | 2 | sysfs 诊断接口 |
| `drivers/mhi/mhi_iface.c` | 1 | channel 接口层 |
| `drivers/mhi/mhi_uci.c` | 4 | ★ 字符设备（用户态通道） |
| `drivers/mhi/mhi.h` | 1 | 头文件 |
| `drivers/mhi/mhi_macros.h` | 1 | 宏 |
| **`drivers/mhi/msm_rmnet_mhi.c`** | 5 | ★★ rmnet 数据通道（蜂窝数据网络接口） |

### B. ESOC 控制（3 个文件）

| 文件 | hunks | 作用 |
|---|---|---|
| `drivers/esoc/esoc_dev.c` | 1 | ★ 核心：上下电、boot 状态机、ioctl |
| `drivers/esoc/esoc-mdm-4x.c` | 1 | MDM 4x 变体的 GPIO 表与操作 |
| `drivers/esoc/esoc-mdm-drv.c` | 1 | MDM 驱动主体 |

### C. PCIe（2 个文件）★ 与我们的移植直接相关

| 文件 | hunks | 作用 |
|---|---|---|
| **`drivers/pci/host/pci-exynos.c`** | **7** | ★★ ch0 支持、`cp2ap_wake` 时序、sysfs 诊断、BAR 窗口 |
| `drivers/pci/host/pcie-designware.c` | 2 | DWC 核心改动 |

### D. USB / HSIC（2 个文件）

| 文件 | hunks | 作用 |
|---|---|---|
| **`drivers/usb/misc/ks_bridge.c`** | **7** | ★★ 三星的 HSIC 桥接层（modem 引导通道） |
| `drivers/usb/host/ehci-hub.c` | 1 | EHCI 改动 |

### E. 其他

| 文件 | hunks | 作用 |
|---|---|---|
| `arch/arm64/mach-exynos/subsystem_restart.c` | 1 | ★ modem crash 后的子系统重启 |
| `arch/arm64/mm/ioremap.c` | 2 | ioremap 改动（可能是为了访问 modem 的保留内存） |
| `arch/arm64/configs/exynos7420-zeroflte_defconfig` | 2 | modem 相关内核配置项 |
| `arch/arm64/boot/dts/Makefile` | 1 | 设备树引用 |

---

## 关键 hunk 摘录（带原文注释）

### 1. pci-exynos.c —— ch0 与 cp2ap_wake 的冲突（**最重要的一条**）

```c
/* [MDM-bringup] 用户态触发 ch0 建链的入口。
 * 背景：ch0 的链路只能由 exynos_pcie_poweron(0) 建立，而它原本的唯一入口是
 * cp2ap_wake 中断 —— 但实测【注册那个中断本身就会打断 MDM9635 PBL 的 HSIC】
 * （gpio-26 在这块 CHN 板上是 modem 的握手脚），所以必须先跳过中断注册、
 * 等 modem 起来后再用它建链：
 *     echo 2 > /sys/bus/platform/devices/10ee0000.pcie0/pcie_sysfs
 */
else if (enable == 2) {
	int rc;
	dev_info(dev, "%s: userspace-triggered exynos_pcie_poweron(ch%d)\n",
			__func__, exynos_pcie->ch_num);
	rc = exynos_pcie_poweron(exynos_pcie->ch_num);
	...
```

**⇒ 这条说明了三件事：**
1. ch0 链路只能由 `exynos_pcie_poweron(0)` 建立
2. **`cp2ap_wake` 中断注册本身会破坏 PBL 的 HSIC 握手**（gpio-26 是握手脚）
3. 所以必须先跳过中断注册，由用户态手动触发建链

### 2. pci-exynos.c —— 两个 BISECT 诊断标志

```c
/* [MDM-bringup][BISECT-5] 诊断标志：ch0 是否在 probe 阶段跳过了 resumed_phydown()。
 * 用一个可读的全局标志，避免再出现"补丁到底生效没有"无法验证的情况
 * （dmesg 环形缓冲太小，开机早期的 dev_info 会被冲掉）。
 * 读取方式：cat /sys/bus/platform/devices/10ee0000.pcie0/pcie_sysfs */
static int g_mdm_skip_phydown;
/* [MDM-bringup][BISECT-6] ch0 是否跳过了 cp2ap_wake 中断注册 */
static int g_mdm_skip_wakeirq;
```

**⇒ 用 sysfs 而不是 printk 的原因：内核命令行 loglevel=4，dev_info(6) 被挡；
   dmesg 环形缓冲又被开机后期的 XactErr 刷掉。这个教训对我们也适用。**

### 3. pci-exynos.c —— BAR0 被分配到 0x0 的问题

```c
/*
 * [MDM-bringup][DIAG-MEMWIN] 把 PCIe 内存窗口的解析结果暴露到用户态。
 * 用途：判断端点 BAR0 被分配到 0x0 的原因 ——
 *   pp->mem.start == 0  → DTB ranges 解析/类型判定有问题
 *   pp->mem.start != 0  → 问题在 pci_assign_unassigned_resources() 的资源树
 */
n += snprintf(buf + n, PAGE_SIZE - n,
	"[MEMWIN] mem.start=0x%llx mem.end=0x%llx mem_size=0x%llx mem_bus=0x%llx\n", ...);
```

**⇒ 说明他们踩过 "端点 BAR0 分配到 0x0" 的坑，用 sysfs 暴露窗口解析结果来定位。**

### 4. esoc_dev.c —— boot 超时 60s → 900s

```c
/* [MDM-bringup] 原为 60000ms；flashless boot 需要逐个镜像会话 + EFS + modem 自身启动，
 * 实测约 250-300s，300s 仍会超时并把 modem 拉进 ramdump 模式。放宽到 900s。 */
if (!wait_for_completion_timeout(&mdm_drv->boot_done,
	msecs_to_jiffies(900000))) {
	dev_err(&esoc_clink->dev, "Unable to boot (CP BOOT UP FAIL - NEED CP DUMP suppressed)\n");
	return -EIO;
}
```

**⇒ 两个信息：**
1. **flashless boot 实测 250~300 秒**（11 个镜像逐个灌）
2. **超时会把 modem 拉进 ramdump 模式**（之后必须冷启动才能恢复）

### 5. esoc_dev.c —— panic 降级为返回错误

```c
-	panic("CP BOOT UP FAIL - NEED CP DUMP");
+	dev_err(...); return -EIO;

case ESOC_PANIC:
-	panic("hello packet timeout or secure boot fail");
+	pr_err("hello packet timeout or secure boot fail (panic suppressed)");
+	return -EINVAL;
```

**⇒ vendor 原始代码在 modem 启动失败时直接 panic —— 开发期间必须降级，否则每次失败都重启。**

### 6. esoc_dev.c —— HSIC ready 的 GPIO 诊断

```c
static void mdm_set_hsic_ready(struct esoc_clink *esoc)
{
	int g = MDM_GPIO(mdm, AP2MDM_HSIC_READY);
	int v0 = gpio_get_value(g);
	pr_err("[MDM-DIAG] set_hsic_ready ENTER gpio=%d before=%d valid=%d\n", g, v0, gpio_is_valid(g));
	gpio_set_value(g, 0);
	msleep(10);
	pr_err("[MDM-DIAG] set_hsic_ready mid after_set0=%d\n", gpio_get_value(g));
	gpio_set_value(g, 1);
	pr_err("[MDM-DIAG] set_hsic_ready EXIT after_set1=%d\n", gpio_get_value(g));
}
```

**⇒ 连 GPIO 的实际电平都要打印验证 —— 说明这块的时序很敏感。**

---

## 怎么用这份 diff

```bash
# 看某个文件的全部 modem 相关改动
grep -A200 "diff --git.*pci/host/pci-exynos.c" evidence/vendor-kernel-modem-hunks.diff | head -80

# 找所有带 MDM-bringup 标记的注释（vendor 的踩坑记录）
grep -B2 -A6 "MDM-bringup" evidence/vendor-kernel-modem-hunks.diff

# 找所有 BISECT 标记（他们逐步二分定位的过程）
grep "BISECT" evidence/vendor-kernel-modem-hunks.diff
```

**⇒ 注意：这份 diff 只包含 **改动**，不含 vendor 内核的完整源文件。
   要拿到完整源码见 `06-给Gemini的调查路线.md` §0。**
