# CMU_FSYS1 共享时钟事故：`pcie1` 时钟 ID 撞号导致 unbind PCIe 打死 UFS

> **⚠️ 初版结论已更正。** 本文最初判断为「UFS 蹭用 PCIe 的 `sclk_phy_fsys1`」，
> 经逐项核对真机 `clk_summary` / DTB / `exynos7-clk.h` / 原厂 `vendor-clk-exynos7420.c`，
> 该判断有误。真实根因是 **三处叠加**（DTS 时钟 ID 撞号 + 门控掩码混入 UFS BTS 位 +
> MSI 排空读错寄存器），完整复盘与修复见 **§十**。
> 文件名沿用旧称以便既有链接不失效。

**日期**：2026-12-10
**触发操作**：`echo 157b0000.pcie > /sys/bus/platform/drivers/exynos7420-pcie/unbind`
**后果**：UFS link startup 全失败 → HBA error → 根分区 `sda20` 变只读 → 大量服务崩溃
**恢复**：`echo b > /proc/sysrq-trigger` 强制重启，全部正常

**一句话根因**：UFS PHY 依赖 `CLK_SCLK_PHY_FSYS1`（`sclk_phy_fsys1`）作参考时钟，
但 UFS 的 DTS **从未声明这个时钟** —— 它一直是靠 PCIe 驱动持有该时钟而"蹭"到的。
PCIe unbind 时 devres 自动 `clk_disable_unprepare()`，UFS 的时钟就跟着没了。

---

## 一、事故时间线

```
t=4640  端点 unbind/bind 失败，设备进 D3cold
         brcmfmac 0000:01:00.0: Unable to change power state from D3cold to D0,
                                device inaccessible

t≈4643  unbind 157b0000.pcie（本次事故的触发点）

t=4698  UFS 开始报错：
         exynos-ufshc 15570000.ufs: link startup: issuing DME_LINKSTARTUP
         exynos-ufshc 15570000.ufs: link startup: DME_LINKSTARTUP ret=1    ×4 轮
         exynos-ufshc 15570000.ufs: link startup failed 1
         exynos-ufshc 15570000.ufs: ufshcd_host_reset_and_restore: Host init failed 1
         exynos-ufshc 15570000.ufs: ufshcd_err_handler: reset and restore failed with err 1
         exynos-ufshc 15570000.ufs: ufshcd_err_handler finished; HBA state error
            （saved_err = 0x4, saved_uic_err = 0x6）

t=4699.7  sd 0:0:0:0: [sda] tag#1 UNKNOWN(0x2003) Result: hostbyte=0x07 driverbyte=DRIVER_OK
          I/O error, dev sda, sector 10164544 op 0x1:(WRITE)
          EXT4-fs warning (device sda20): ext4_end_bio:366: I/O error 10 writing to inode …
          JBD2: I/O error when updating journal superblock for sda20-8
          EXT4-fs (sda20): I/O error while writing superblock
          ★ EXT4-fs (sda20): Remounting filesystem read-only

t=4700+  服务连锁崩溃：
          snowluma.service: Main process exited, code=killed, status=7/BUS
          arris-probe.service: Main process exited, code=killed, status=11/SEGV
          g9209-volte.service: Failed with result 'exit-code'

t=4710   连 READ 都开始失败：
          EXT4-fs warning (device sda20): dx_probe:633: inode #130818: lblock 0:
                     comm bash: error -EIO reading directory block
          I/O error, dev sda, sector 11360856 op 0x0:(READ)

之后      mount / df / ps 全部读不到（/proc 走只读路径也失败）
          内核还活着（loadavg 2.58），但整个系统已不可用
```

---

## 二、决定性证据：时钟计数器

事故当时 `cat /sys/kernel/debug/clk/clk_summary`：

```
   clock                          enable_cnt  prepare_cnt  ...
   sclk_phy_fsys1_26m                  1           1       26000000  … deviceless no_connection_id
   sclk_phy_fsys1                      0           0       26000000  … deviceless no_connection_id
   aclk_fsys1_200                      1           1      200000000  … deviceless no_connection_id
```

**⇒ `sclk_phy_fsys1` 的 `enable_cnt = 0`** —— 正常工作时应该是 1（由 `157b0000.pcie` 持有）。
**⇒ 而且注意 `deviceless` / `no_connection_id`：unbind 之后它已经**没有任何消费者**了。**

---

## 三、完整因果链（四步）

### 步骤 1：PCIe 驱动持有 `CLK_SCLK_PHY_FSYS1`

`arch/arm64/boot/dts/exynos/exynos7420-zeroflte.dts:1577`

```dts
clocks = <&clock_fsys1 CLK_ACLK_FSYS1_200>,
         <&clock_fsys1 CLK_SCLK_PHY_FSYS1>,      ← ★ 就是 clk_summary 里的 sclk_phy_fsys1
         <&clock_fsys1 CLK_SCLK_PHY_FSYS1_26M>;
clock-names = "aclk", "sclk_phy", "sclk_phy_26m";
```

`drivers/pci/controller/dwc/pci-exynos7420.c:117`

```c
static const struct clk_bulk_data exynos7420_pcie_clk_list[] = {
	{ .id = "aclk" },          /* CLK_ACLK_FSYS1_200 */
	{ .id = "sclk_phy" },      /* CLK_SCLK_PHY_FSYS1   ← ★ */
	{ .id = "sclk_phy_26m" },  /* CLK_SCLK_PHY_FSYS1_26M */
};
```

probe 里 `devm_clk_bulk_get` + `clk_bulk_prepare_enable` → `enable_cnt = 1`。

### 步骤 2：UFS **从未**声明这个时钟

`arch/arm64/boot/dts/exynos/exynos7.dtsi` 里 UFS 相关节点：

```dts
ufs@15570000 {
	compatible = "samsung,exynos7-ufs";
	clocks = <&clock_fsys1 ACLK_UFS20_LINK>,
	         <&clock_fsys1 SCLK_UFSUNIPRO20_USER>;
	clock-names = "core_clk", "sclk_unipro_main";
	phys = <&ufs_phy>;
	phy-names = "ufs-phy";
};

ufs-phy@15571800 {
	compatible = "samsung,exynos7-ufs-phy";
	clocks = <&clock_fsys1 SCLK_COMBO_PHY_EMBEDDED_26M>,
	         <&clock_fsys1 PHYCLK_UFS20_RX1_SYMBOL_USER>,
	         <&clock_fsys1 PHYCLK_UFS20_RX0_SYMBOL_USER>,
	         <&clock_fsys1 PHYCLK_UFS20_TX0_SYMBOL_USER>;
	clock-names = "ref_clk", "rx1_symbol_clk", …;
};
```

**⇒ 两个节点都没有 `CLK_SCLK_PHY_FSYS1`。**

### 步骤 3：该时钟是**门控时钟**，门控位由 SYSREG 直接控制

`drivers/clk/samsung/clk-exynos7.c:577`

```c
GATE(CLK_SCLK_PHY_FSYS1, "sclk_phy_fsys1", "dout_sclk_phy_fsys1",
     ENABLE_SCLK_TOP1_FSYS11, …)
```

而我们的 PCIe 驱动为了绕开 CCF 的限制，**直接写 SYSREG 门控寄存器**：

`drivers/pci/controller/dwc/pci-exynos7420.c:96`

```c
#define EXYNOS7420_FSYS1_PCIE_SCLK11_GATES (BIT(0) | BIT(8) | BIT(12) | BIT(16))
```

`gates_set(ep, false)`（remove 最后一步）会把 `SCLK11` 寄存器的这些 bit 清掉，
其中 `BIT(0)` 就是 `sclk_phy_fsys1` 的硬件门控。

### 步骤 4：unbind → devres 自动关时钟 → UFS 失血

`exynos7420_pcie_remove()`（`pci-exynos7420.c` 末尾）：

```c
dw_pcie_host_deinit(&ep->pci.pp);
devm_free_irq(&pdev->dev, ep->pci.pp.irq, ep);
gpiod_set_value_cansleep(ep->perst_gpio, 1);      /* assert reset */
exynos7420_pcie_phy_all_power_down(ep, true);
exynos7420_pcie_pmu_power(ep, false);
if (ep->wl_en_gpio)
	gpiod_set_value_cansleep(ep->wl_en_gpio, 0);
exynos7420_pcie_gates_set(ep, false);             /* ★ 清 SCLK11 BIT(0) 等门控 */
/* 返回后 devres 自动 clk_bulk_disable_unprepare() → sclk_phy_fsys1 enable_cnt 1→0 */
```

**⇒ 从此 UFS PHY 没有参考时钟，`DME_LINKSTARTUP` 反复返回 1，最终 HBA error。**

---

## 四、为什么这个问题一直没暴露

**因为 **PCIe 一直在 probe 成功并且从不 unbind**。**

这台机器上：
- WiFi（`157b0000.pcie`）从开机动到关机，中间从没被 unbind 过
- 所以 `sclk_phy_fsys1` 的 `enable_cnt` 一直是 1
- UFS 白拿这个时钟，工作得好好的

**⇒ 这是一个典型的「隐式依赖」缺陷：UFS 的正确性建立在一个它自己没声明的资源上，
而那个资源恰好由邻居驱动持有。**

**⇒ 平时看不出来，一旦邻居下线（unbind / probe 失败 / 进入 low-power），就炸。**

---

## 五、修复方案（按推荐度）

### ✅ 方案 A（正确修法，推荐）：让 UFS 自己声明并持有该时钟

**改 DTS**（`arch/arm64/boot/dts/exynos/exynos7.dtsi`），给 UFS PHY 节点加上
`CLK_SCLK_PHY_FSYS1`：

```dts
ufs-phy@15571800 {
	clocks = <&clock_fsys1 SCLK_COMBO_PHY_EMBEDDED_26M>,
	         <&clock_fsys1 CLK_SCLK_PHY_FSYS1>,        /* ★ 新增 */
	         <&clock_fsys1 PHYCLK_UFS20_RX1_SYMBOL_USER>,
	         <&clock_fsys1 PHYCLK_UFS20_RX0_SYMBOL_USER>,
	         <&clock_fsys1 PHYCLK_UFS20_TX0_SYMBOL_USER>;
	clock-names = "ref_clk", "sclk_phy", "rx1_symbol_clk", …;
};
```

**优点**：语义正确，UFS 自给自足，unbind PCIe 不再影响 UFS。
**风险**：这是 **exynos7.dtsi**（上游共享文件），改动会影响其他 exynos7 板子；
建议先在 `exynos7420-zeroflte.dts` 里用 `&ufs_phy { clocks = ...; }` 覆盖，验证后再提上游。

**⚠️ 必须先确认硬件**：`CLK_SCLK_PHY_FSYS1` 到底是 combo PHY 的共享参考，
还是只是 PCIe 专用、UFS 靠巧合（例如 S-Boot 遗留的门控状态）在工作。
验证方法见 §七。

### ✅ 方案 B（立即防护，先做这个）：把时钟标记为 `CLK_IS_CRITICAL`

`drivers/clk/samsung/clk-exynos7.c:577` 附近，给 `CLK_SCLK_PHY_FSYS1` 加上
`CLK_IS_CRITICAL`：

```c
GATE(CLK_SCLK_PHY_FSYS1, "sclk_phy_fsys1", "dout_sclk_phy_fsys1",
     ENABLE_SCLK_TOP1_FSYS11, CLK_IS_CRITICAL, …)
```

或在板级 DTS 里用 `assigned-clocks` + 一个永不释放的 consumer。

**优点**：一行改动，立刻消除"unbind PCIe 打死 UFS"的风险。
**代价**：该时钟永不关闭（功耗略增，26 MHz 门控本身可忽略）。
**⇒ 建议在做对方案 A 之前先上 B，作为安全网。**

### ⚠️ 方案 C（不推荐）：PCIe 驱动 remove 时不禁用 `sclk_phy`

```c
/* 别这么做 */
clk_bulk_disable_unprepare(ARRAY_SIZE(list) - 1, list);  /* 漏掉 sclk_phy */
```

**为什么不推荐**：拿了时钟就该放，这是 CCF 的约定。漏放会让 clock 引用计数泄漏，
以后排查更难，而且换个板子/换个内核版本行为会变。

---

## 六、立即防护措施（在修好之前）

**⇒ 绝对不要执行以下命令**（会让根分区变只读，只能强制重启）：

```bash
# ✗ 会打死 UFS
echo 157b0000.pcie > /sys/bus/platform/drivers/exynos7420-pcie/unbind

# ✗ 会让 WiFi 端点永久丢失（进 D3cold 出不来）
echo 0000:01:00.0 > /sys/bus/pci/drivers/brcmfmac/unbind
```

**⇒ 如果已经执行并出问题**：

```bash
# 唯一恢复手段（根分区只读时 sync 也会失败，直接 sysrq）
echo b > /proc/sysrq-trigger
```

---

## 七、复现与验证方法

### 复现（**在能承受重启的机器上做**）

```bash
# 1. 确认初始状态
grep sclk_phy_fsys1 /sys/kernel/debug/clk/clk_summary     # enable_cnt 应为 1
grep ' / ' /proc/mounts                                    # 应为 rw

# 2. 触发（会打死 UFS）
echo 157b0000.pcie > /sys/bus/platform/drivers/exynos7420-pcie/unbind

# 3. 观察
grep sclk_phy_fsys1 /sys/kernel/debug/clk/clk_summary     # 应变成 0
dmesg | grep -E "exynos-ufshc|DME_LINKSTARTUP" | tail      # 应出现 ret=1
grep ' / ' /proc/mounts                                    # 应变成 ro

# 4. 恢复
echo b > /proc/sysrq-trigger
```

### 验证方案 A 是否有效

```bash
# 应用方案 A 后：
grep sclk_phy_fsys1 /sys/kernel/debug/clk/clk_summary
#   期望：enable_cnt = 2（PCIe + UFS 各持一个引用）
#   然后 unbind PCIe，应变成 1，且 UFS 继续工作、根分区保持 rw

echo 157b0000.pcie > /sys/bus/platform/drivers/exynos7420-pcie/unbind
dmesg | grep -E "exynos-ufshc|DME_LINKSTARTUP" | tail      # 应无新错误
grep ' / ' /proc/mounts                                    # 应仍是 rw
echo 157b0000.pcie > /sys/bus/platform/drivers/exynos7420-pcie/bind   # 再绑回来
```

### 验证硬件真相（方案 A 的前提）

需要确认 `sclk_phy_fsys1` 是否真的是 combo PHY 共享参考。三个手段：

1. **查原厂 3.10 源码**：`Exynos7420/android_kernel_samsung_universal7420`
   的 `drivers/ufs/` 和 `drivers/clk/samsung/clk-exynos7420.c`，
   看 UFS 是否 `clk_get` 过 `sclk_phy_fsys1`
2. **查原厂 DTB 反编译**（`ctc_stock.dts`）：UFS 节点的 `clocks` 列表
3. **实测**：只给 UFS 打开这个时钟（保持 PCIe 未 probe），看 UFS 能否 link up

---

## 八、相关文件与行号速查

| 文件 | 关键位置 | 内容 |
|---|---|---|
| `arch/arm64/boot/dts/exynos/exynos7420-zeroflte.dts` | 1577–1579 | PCIe 时钟列表（含 `CLK_SCLK_PHY_FSYS1`） |
| `arch/arm64/boot/dts/exynos/exynos7.dtsi` | ufs / ufs-phy 节点 | UFS 时钟列表（**缺** `CLK_SCLK_PHY_FSYS1`） |
| `drivers/clk/samsung/clk-exynos7.c` | 577 | `GATE(CLK_SCLK_PHY_FSYS1, "sclk_phy_fsys1", …)` |
| `drivers/clk/samsung/clk-exynos7.c` | 599–600 | `GATE(CLK_SCLK_PHY_FSYS1_26M, …)` |
| `drivers/pci/controller/dwc/pci-exynos7420.c` | 117–121 | 驱动的 `clk_bulk_data` 列表 |
| 同上 | 96 | `EXYNOS7420_FSYS1_PCIE_SCLK11_GATES`（含 `BIT(0)`） |
| 同上 | 末尾 | `exynos7420_pcie_remove()` → `gates_set(ep, false)` |
| `drivers/ufs/host/ufs-exynos.c` | 555–600 | 只读 `core_clk` / `sclk_unipro_main` 的速率 |

---

## 九、教训

1. **共享时钟域（CMU_FSYS1）里，任何"直接写门控寄存器"的操作都要先问：
   这个 bit 还管着谁？** 我们的 PCIe 驱动为了绕 CCF 限制直接写 SYSREG，
   所以 CCF 完全不知道它动了 `sclk_phy_fsys1` 的门控。
2. **隐式依赖比显式依赖危险**：UFS 能工作是因为邻居持有资源。
   这类 bug 只在邻居下线时暴露，而那时已经很难查。
3. **unbind 一个 PCIe 控制器，可能连带打死存储。** 在一个根分区就跑在这块
   UFS 上的系统里，任何 PCIe/PHY/时钟相关的实验都要先想清楚爆炸半径。
4. **强制重启是最后手段且有效**：根分区只读时 `sync` 会失败，
   直接 `echo b > /proc/sysrq-trigger` 即可，文件系统本身没坏（重启后 `fsck` 未报错）。

---

## 十、2026-12-10 深入复盘更正与彻底修复（内核 `#15`）

对真机正常启动态 `clk_summary`、DTB 反编译、`exynos7-clk.h` 及原厂 `vendor-clk-exynos7420.c` 逐项核对后，发现上文初版分析中「UFS 蹭 `sclk_phy_fsys1`」存在**两处偏差**，真实根因由**三处叠加 bug** 构成，现已全部修复：

### 1. 真实根因 1：DTS 时钟 provider 与 ID 错配撞号（最直接诱因）

- 本板因 `CMU_TOP1 (0x105e0000)` 读 `+0x000` 触发 SEA，已将其 `disabled`/删除，并用板级 `fixed-clock` 桩（`fsys1_aclk200` / `fsys1_phy` / `fsys1_phy26m`）替代；因此 `clk_summary` 中的 `sclk_phy_fsys1` 原本就是无硬件门控的固定时钟桩，**正常工作时 `enable_cnt` 本就是 `0`**。
- 原 `exynos7420-zeroflte.dts` 的 `pcie1` 节点误写了：
  ```dts
  clocks = <&clock_fsys1 CLK_ACLK_FSYS1_200>,      /* TOP1 ID 10 → FSYS1 ID 10 = PHYCLK_UFS20_TX0_SYMBOL_USER */
           <&clock_fsys1 CLK_SCLK_PHY_FSYS1>,      /* TOP1 ID 11 → FSYS1 ID 11 = OSCCLK_PHY_CLKOUT_EMBEDDED_COMBO_PHY */
           <&clock_fsys1 CLK_SCLK_PHY_FSYS1_26M>;  /* TOP1 ID 12 → FSYS1 ID 12 = SCLK_COMBO_PHY_EMBEDDED_26M */
  ```
- 主线 `ufs_phy` 未声明 ID 11（`OSCCLK_PHY_CLKOUT_EMBEDDED_COMBO_PHY`，`ENABLE_SCLK_FSYS12` bit 4，原厂 UFS `ref_clk_1`），仅靠 `CLK_IGNORE_UNUSED` 维持开启；但撞号后 `157b0000.pcie` 成了它的**唯一 CCF 持有者**（`enable_cnt=1`）。一旦 unbind `157b0000.pcie`，devres 把它 `1→0` 并清零 `ENABLE_SCLK_FSYS12[4]`，瞬间切断 UFS Combo PHY 24 MHz 晶振时钟。

### 2. 真实根因 2：`pci-exynos7420.c` 门控掩码误包含两个 UFS BTS 时钟位

核对 `vendor-clk-exynos7420.c:2739-2765`：
- `ENABLE_ACLK_FSYS1 BIT(18)` = `aclk_bts_embedded`（**UFS**，WiFi1 是 `BIT(17)`）
- `ENABLE_PCLK_FSYS1 BIT(27)` = `pclk_bts_embedded`（**UFS**，WiFi1 是 `BIT(26)`）

`exynos7420_pcie_remove()` 调用 `exynos7420_pcie_gates_set(ep, false)` 时把这两个 UFS BTS 时钟位一并清零。

### 3. 顺带发现的 WiFi B 型根因：`exynos7420_pcie_irq_handler()` MSI 循环读错寄存器

`exynos7420_pcie_host_init()` 在 **`IRQ_EN_LEVEL`** 中使能了 `EXYNOS7420_PCIE_IRQ_MSI_ENABLE (BIT(1))`，但中断处理循环中误读并清除了 **`IRQ_PULSE`** 而非 **`IRQ_LEVEL`**，导致密集 MSI 期间漏采二次 MSI，诱发 `brcmfmac` MSGBUF 环失步（`msgbuf_query_dcmd: Timeout`）。

### 4. 已落地的 4 项修复（内核 `7.4.0-rc5-dirty-camera #15`）

1. `arch/arm64/boot/dts/exynos/exynos7420-zeroflte.dts`：`pcie1` 改为引用板级固定时钟桩 `<&fsys1_aclk200>, <&fsys1_phy>, <&fsys1_phy26m>`（与 `pcie0` 对齐，且 DTB 缩小 12 B 至 `40,771 B`）。
2. `drivers/clk/samsung/clk-exynos7.c`：`OSCCLK_PHY_CLKOUT_EMBEDDED_COMBO_PHY` 由 `CLK_IGNORE_UNUSED` 升级为 **`CLK_IS_CRITICAL`**，永久禁止关闭 UFS 24 MHz 晶振时钟。
3. `drivers/pci/controller/dwc/pci-exynos7420.c`：
   - 从 `EXYNOS7420_FSYS1_PCIE_ACLK_GATES` / `PCLK_GATES` 移除 UFS 专属的 `BIT(18)` 与 `BIT(27)`（至此 `CMU_FSYS1` 内 WiFi1 与 UFS 门控位 100% 互斥）；
   - `exynos7420_pcie_irq_handler()` MSI 排空循环改读/清 **`EXYNOS7420_PCIE_IRQ_LEVEL`**；
   - `exynos7420_pcie_remove()` 在拉低 `PERST` 前补齐 `exynos7420_pcie_stop_link()`。
4. `device-config/wifi-recover.sh` v4 已部署到 `/usr/local/bin/wifi-recover.sh`（SHA256 一致）。
