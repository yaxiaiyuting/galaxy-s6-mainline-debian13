# Samsung Galaxy S6 (SM-G9209 / zeroflte) — Mainline Linux 7.4-rc5 + Debian 13

> 把一台 2015 年的国行电信版 Galaxy S6（Exynos 7420 + **外挂** Qualcomm MDM9635）跑成
> 一台**能打电话、能发短信、能上 4G** 的 Debian 13 桌面 / 无头服务器。
>
> **内核**：Linux `7.4.0-rc5`（mainline，非 vendor）　**用户态**：Debian 13 `trixie` arm64
> **桌面**：GNOME 48 / Wayland（Mesa 25 panfrost）　**语音**：PipeWire + ALSA UCM2

---

## 🎯 一句话现状

**手机该有的功能，除了摄像头和指纹（正在适配），已经全部能用。**

- ✅ **外挂基带全线打通** —— HSIC + PCIe/MHI，电信 4G LTE 实网、**VoLTE 双向高清通话**、
  SMS-over-IMS、多星座 GNSS，连续拷机 4 小时 41 分钟零崩溃
- ✅ **音频全线打通** —— WM1840(CS47L85) + MAX98505，物理外放、听筒、主麦/副麦/耳机麦，
  麦克风 SNR > 40 dB
- ✅ **桌面电话/短信** —— Debian 官方 `gnome-calls` + `chatty`，来电直达桌面
- 🚧 **摄像头** —— 施工蓝图已出，P1 高可行（先攻前摄 S5K4E6 直连 CSIS1 + libcamera SoftISP）
- 🚧 **指纹** —— 施工蓝图已出，P2 中高风险（需移植 `gud-exynos7420` + 逆向 Trustonic 桥接）

---

## 📊 当前状态

### 核心平台

| 功能 | 状态 | 说明 |
|---|---|---|
| **启动链** | ✅ | S-Boot → uniLoader（裸机）→ mainline Image（BOOT 分区） |
| **内核** | ✅ | **7.4.0-rc5-dirty**（mainline + 自写移植补丁） |
| **8 核 SMP** | ✅ | 4×Cortex-A57 @2.1GHz + 4×Cortex-A53 @1.4GHz，`schedutil` |
| **定时器** | ✅ | CNTVOFF_EL2 workaround（EL1 入口固件不配 CNTVOFF，改用 CNTPCT） |
| **UFS** | ✅ | 32 GB，`/dev/sda20` 挂 Debian 根 |
| **显示** | ✅ | 移植版 `exynos7_drm_decon.c`（DECON + DSIM，i80 + TE 同步），`/dev/dri/card1` |
| **GPU** | ✅ | panfrost，Mali-T760，devfreq 266/420/544/700 MHz |
| **触摸** | ✅ | STMFTS；需用户态 LDO15 断电复位（见下） |
| **触摸按键** | ✅ | mbr-touchkey（Cypress） |
| **WiFi** | ✅ | BCM4358 over PCIe（自写 701 行 PCIe host 驱动），5 GHz / 802.11ac |
| **电池/充电** | ✅ | MAX77843 fuel gauge + 可控 charger（写保护解锁 + readback 校验） |

### 外设（2026-12 新打通）

| 功能 | 状态 | 说明 |
|---|---|---|
| **外挂基带** | ✅ **已完成** | MDM9635：HSIC 冷启动 + Sahara 装载 12 镜像 + PCIe0 `17cb:0300` + MHI v1.0 + QMI |
| **4G LTE 数据** | ✅ 实网 | 电信 Band 3 FDD，`mhi_hwip0` 公网 IPv4，525,364 B 零丢包，下行 ~4.6 Mbps |
| **VoLTE 通话** | ✅ 实网 | 电信 10000 实拨接通，AMR-WB 收发对等，听筒/免提/耳机切换正常 |
| **短信** | ✅ 实网 | SMS-over-IMS（TS 24.341），GSM-7 + 中文 UCS-2 + 长短信 UDH 重组 |
| **GNSS** | ✅ | GPS / GLONASS / BeiDou 多星座 1 Hz NMEA |
| **音频外放** | ✅ | WM1840 AIF4 → MAX98505，用户实耳确认响亮清晰 |
| **通话音频** | ✅ | WM1840 AIF2 ↔ 基带 C2C，FLL2/ASYNCCLK_1 8/16 kHz + ASRC1 双向换率 |
| **麦克风** | ✅ | DMIC 主麦 + MICVDD 电荷泵，1 kHz 环回 SNR > 40 dB |
| **桌面电话/短信** | ✅ | `gnome-calls` 48.2 + `chatty` 0.8.7 + `callaudiod`，ModemManager1 D-Bus 桥接 |

### 正在适配中

| 功能 | 状态 | 计划 |
|---|---|---|
| **摄像头** | 🚧 P1 高可行 | 前摄 `S5K4E6` 直连 `CSIS1/BNS_B`（零 C2 依赖）+ `libcamera 0.4.0 SoftISP` → 再攻后摄 `IMX240`/`S5K2P2` + `73C2` Companion ISP |
| **指纹** | 🚧 P2 中高风险 | 先做 `MC_FC_INFO` CPU0 冒烟测试确认 `t-base-302A` 存活 → 移植 `gud-exynos7420` → 逆向 `libbauthtzcommon.so` 对接 `fprintd` |

> 两大子系统的寄存器级施工蓝图已完整产出（含闭源库 Ghidra 反编译、16 条 `BAuth_*` TCI
> 结构体、三颗 Sensor 固件寄存器表、`S5C73C2` SPI1 加载协议），见 [文档索引](#-文档索引)。

### 桌面与系统

| 功能 | 状态 | 说明 |
|---|---|---|
| **Debian 13** | ✅ | 13.8，glibc 2.41，systemd 257.13，GTK4 4.18.6 |
| **GNOME 48** | ✅ | gnome-shell 48.7 + mutter 48.7 + Mesa 25.0.7，**Wayland** 会话 |
| **无头模式** | ✅ | `g9209-headless-on/off`：熄屏 + 触摸断电 + 停合成器，`MemAvailable` 204 MB → **2438 MB** |
| **zram 多级压缩** | ✅ | 主 lz4 + 二级 lz4hc，冷页重压缩实测 −20.5% |
| **蓝牙** | ✅ | UART 传输层已移植 |

---

## 🆕 2026-12 重大进展

### 1. 外挂基带 MDM9635 全线打通（`docs/基带-MDM9635主线适配完整成功报告-20261209.md`）

**这是本项目最难的一关。** MDM9635 没有自己的 flash，每次上电都要 AP 通过 HSIC 灌入
12 个固件镜像（61.5 MB），然后 modem 才会在 PCIe 上现身，接着跑 MHI 协议栈、QMI 控制面，
最后才能读卡、上数据、打电话。

| 阶段 | 内容 | 实测证据 |
|---|---|---|
| **Stage 0** | 关键分区只读备份 | `RADIO`/`EFS`/`m9kefs1-3`/`PARAM` SHA-256 校验通过 |
| **Stage 1** | GPIO 冷启动 + HSIC PHY 枚举 | `05c6:9008` 出现，`libgpiod v2` 精确时序 |
| **Stage 2** | Sahara v2 固件装载 | `/usr/local/bin/g9209-sahara`，**12/12 镜像 2.8 秒**（61,522,848 B, ~21.8 MB/s）→ `MDM2AP_STATUS=1` |
| **Stage 3** | PCIe0 + MHI v1.0 双链路 | `155c0000.pcie` Gen1 x1 建链 0.22 s，`17cb:0300` + `05c6:909e` 八接口全枚举，MHI 进 `M0`/`Mission Mode`，5 个 MSI 就绪，`wwan0qmi0` + `mhi_hwip0` UP |
| **Stage 4** | QMI + 双卡 4G + GNSS/VOICE/WMS | 连续拷机 **16,888 s**，CPU 占用 `0.0%`，RSS 1.49 MB；双卡零锁识别；电信 LTE 实网 30/30 ping 零丢包（均值 63.7 ms）；TUNA 镜像 3.43 MB/6 s |

**攻克的 7 个决定性根因**（全部有反汇编与真机证据，详见报告 §二）：

1. **PCIe OBATU 窗口上限** —— MDM9635 的 `pcie_set_obatu` 要求 `size <= 0x3f7fa000`，
   超过就自我复位；必须把 MHI 的 `iova_stop` 压到 `0x7f7effff`
2. **MHI v1.0 `er_ctxt` 数组大小与 `MHICFG` 寄存器** —— 主线按 v2 假设，`er_ctxt` 长度对不上
3. ~7. 其余见报告

### 2. 音频与 VoLTE 通话闭环（`docs/音频麦克风与4G-VoLTE通话短信完整适配报告-20261210.md`）

- **麦克风**：修复 WM1840 `MICVDD` 电荷泵（`MADERA_MIC_CHARGE_PUMP_1` → CP2 使能）
  + `IN1L` DMIC 路由（原厂 `wlf,inmode = 2` 是**数字麦**，之前误配成模拟）
  → 1 kHz 声学环回 `20,979.5` vs 底噪 `2.4`（**SNR > 40 dB**）
- **VoLTE**：AP 侧直调 QMI UIM `0x0034` 做 USIM 硬件 AKA + 用户态 RFC 4303
  Transport-Mode ESP（`SOCK_RAW 50`，不需要 `CONFIG_INET6_ESP`）→ 实网 `SIP/2.0 200 OK`
- **通话质量三连修**：
  1. 接通第 1 秒挂断（`SIP 487`）—— 补全 `UPDATE` / 会话内 `re-INVITE` 的 SDP Answer
  2. 双向无声 —— GStreamer `rtpamr` 只支持 `octet-align=1`，网络切到 `oa=0`；
     自写**比特级 RFC 4867 `oa=0 ↔ oa=1` 实时转换中继**
  3. 听筒/麦克风无声 —— `VoiceCall.conf` 原来指向基带直连口 `AIF2` 并清了 `AIF1TX1`，
     重写为全部走 AP VoLTE 的 `AIF1` 通路

### 3. 网络锁研究闭环（`docs/基带-研究结论书-G9209-MDM9635-20261210.md`）

研究结论：**这台机器没有"可以拨动的网络锁开关"**。

- 固件完整性是**三级签名链**：ARM PBL（OTP 熔断根）→ SBL1 → **CP PBL**（Hexagon Boot ROM）
- `qdsp6sw.mbn` 的认证者是 CP PBL 的 RSA，不是 SBL1（该镜像 `AUTH=0`）、也不是 MBA
- 定制版与全网通的差别**全在签名固件里**：`PolicyMan` 12,426 B（`subs id="2"` 限死 GSM）
  vs 839 B（无限制），硬件完全相同
- 两套 PKI 互不相认（CTC `b7d5551d8884` / CHC `cf9bd018760a`）
- **更正**："网络锁"应修正为 **槽1 电气/接口差异 + 槽2 签名策略限制**，两者互不相干

---

## 🚧 正在适配中

### 摄像头（`docs/摄像头与指纹子系统深度拆解与施工蓝图-20261209.md`）

**硬件**：后摄 `IMX240` / `S5K2P2`（16MP + `AK7345` AF + `Rumba/IDG2030` OIS
+ **`73C2` Companion ISP**）；前摄 `S5K4E6`（5MP）；副 PMIC `S2MPB02 @ 0x59`。

**瓶颈**：
1. `PD_CAM0/PD_CAM1` 上电与 `CMU_CAM0/1` 剥离（`CMU_CAM1` 基址 `0x146D0000`）
2. `CSIS v3.2` + `FIMC-BNS (FLITE)` 直接 DMA 抓 Bayer RAW
3. 后摄被 `73C2` Companion ISP 串联，内核无 I2C 初始化表

**路线**：先攻**前摄 `S5K4E6` 直连 `CSIS1/BNS_B`**（零 C2 依赖、原厂自带开源初始化表）+
`libcamera 0.4.0` 的 `SoftISP`（Debian 13 已预装）打通全栈，再攻后摄。

### 指纹（同上文档）

**硬件**：Synaptics Validity `VFS7xxx`（本机实证为 **`Viper`**），
`SPI4 @ 0x14D70000` + `GPV7 @ 0x14CA0000`，绑定 Trustonic `t-base-302A`
（Secure Driver + Trustlet 双二进制）。

**瓶颈**：
1. `SPI4` 与 `GPV7` 经 TZPC 硬锁死（REE 无法绕过）
2. 需把 vendor 的 `gud-exynos7420` 移植到 Linux 7.4
3. 需逆向 `libbauthtzcommon.so` 的 `fp_tci`/`fpdr_tci` 结构体并对接 `fprintd` D-Bus

**关键发现（降低了复杂度）**：`libbauthtzcommon.so` 虽链接 `libion`，但 `crypt_mem_init()`
仅在 `ro.chipname == "exynos5430"` 时执行 —— **Exynos 7420 零 `/dev/ion`、零
`/dev/s5p-smem` 依赖**，全部通信只靠两块 `malloc(0x7D000)` + `mcMap()`。
⇒ 无需移植 ION/SMEM 驱动，用户态通信栈复杂度骤降约 70%。

**路线**：先做零风险的 `MC_FC_INFO (0xFF000002)` CPU0 冒烟测试确认 `t-base` 存活，
再移植 `gud` + 原生 glibc 版 `fprintd` 守护进程（Debian 13 源内置 `fprintd`）。

---

## 🔥 7.4-rc5 阶段的核心发现

### 1. `nokaslr` 静静打死 PID 1（最坑的一个）

7.4 阶段把内核换成 mainline 后，加上 `nokaslr` 会导致：

```
# → Kernel panic - not syncing: Attempted to kill init! exitcode=0x00000200
```

根因是 `nokaslr` 改变了 KASLR 布局后与 7420 的**物理内存映射假设**冲突。
**结论：不要加 `nokaslr`。**

（完整链条、QEMU 复现、被证伪的 6 条旧假设见
`src/linux-7.4-rc5-migration/audit/Z-ROOTCAUSE.md`）

### 2. 触摸：必须在**显示驱动起来之后**断电复位，且断电要 2 秒

`stmfts` 的复位时机比断电时长更关键：
- 太早复位（显示还没起来）→ 复位无效
- 断电不足 2 秒 → 芯片内部电容没放干净，复位不彻底

见 `src/linux-7.4-rc5-migration/audit/Z-TOUCH-REPOWER.md`。

### 3. 内存：mutter 的 shmem 无界增长（约 30 MB/分钟）

图形界面开约 1 小时就能吃光 2.9 GiB。嫌疑是 panfrost tiler heap 页不可回收。
**当前规避：无头模式**（`MemAvailable` 从 204 MB → 2438 MB）。

### 4. 便宜的提速（都不改代码，改配置即可）

见 `src/linux-7.4-rc5-migration/audit/Z-PERF-6.6-to-7.4.md`。

### 5. Debian 12 → 13 升级踩到的两个坑

见 `docs/` 相关记录。

---

## 🕰️ 6.6 阶段的十道坎（历史，仍然有效）

### 1. CNTVOFF_EL2 未初始化 —— 定时器全崩

S-Boot 从 EL1 进入 Linux，不配 `CNTVOFF_EL2`，而 `CNTVOFF` 只有 EL2 能写。
结果每颗 CPU 的 `CNTVCT` 带随机偏移，printk 时间戳在 CPU 间跳几十亿 tick。
**修复：改用物理计数器 `CNTPCT`**（已作为独立补丁提交上游，见 `upstream/`）。

### 2. PID 1 handover —— systemd 无法启动

见 `docs/systemd根因与PID1修复-20261019.md`。

### 3. 显示：6.6 阶段靠 simpledrm 绕开 DECON（7.4 已改为移植 exynos-drm）

见 `docs/exynos_drm移植-20261020.md`、`docs/TE同步实现-20261024.md`。

### 4. WiFi（BCM4358 over PCIe）

自写 701 行 PCIe host 驱动。踩过**四种故障型**：

| 型 | 现象 | 根因 | 文档 |
|---|---|---|---|
| A | D3cold / MMIO 全 `0xffffffff` | 时钟没被驱动持有 | `docs/WiFi掉线根治-时钟与MSI双修复-20261110.md` |
| B | 数百条 `msgbuf_query_dcmd: Timeout` | 固件 MSGBUF 失步 | `docs/WiFi第二次故障-B型固件挂死与自动恢复-20261117.md` |
| C | `IRQ57: set affinity failed(-22)` | CPU 热插拔打断 PCI-MSI 亲和性 | `docs/WiFi第三次故障-CPU热插拔打断MSI-Three故障型总结-20261119.md` |
| D | 每天几十次自断连 | NetworkManager MAC 随机化 | `docs/WiFi第四型-NM的MAC随机化导致自我断连-20261122.md` |
| **E** | 连不上，NM 报 `ssid-not-found`；`msgbuf_query_dcmd: Timeout` 刷屏，但 `carrier` 仍是 1 | **固件 MSGBUF 失步 + 看门狗判据错误**（v3 见 carrier=1 就早退，从未执行过恢复） | `docs/WiFi第五型-固件失步叠加看门狗缺陷与共享时钟事故-20261210.md` |

### 时钟 / 电源 / 共享资源

| 文档 | 内容 |
|---|---|
| ★ `docs/CMU_FSYS1共享时钟-UFS蹭PCIe时钟导致的根分区只读事故-20261210.md` | **UFS 隐性依赖 PCIe 的 `sclk_phy_fsys1`**：unbind PCIe 控制器 → UFS 失去参考时钟 → 根分区只读。含完整因果链（4 步）、三个修复方案、复现与验证方法、行号速查 |
| `docs/死区不存在-CMU启用-20261024.md` | AXI 死区排查（早期） |

### 5. GPU（panfrost）—— 电源域不能断电

### 6. 电池驱动 —— `power_supply` 的 `drv_data` 陷阱

### 7. 硬件 I2C 门控不可控 → 改用 i2c-gpio

### 8. 主线上电后充电根本没开（`CHG_EN=0`）

### 9. 启动时串口终端卡住几十秒（rc 日志阻塞）

### 10. 其他

见 `docs/` 目录。

---

## 📦 目录结构

```
patches/                内核补丁（全量 + 按子系统拆分）
loader/                 uniLoader 补丁（裸机 loader + USB 控制台 + 看门狗）
bringup/                initramfs 相关（rc / pmsg-init.c / 构建脚本）
configs/                内核配置（p404/p409/p411/p412 各阶段快照）
device-config/          板级配置与踩坑记录
drivers/                自写的 out-of-tree 驱动源码
  ├ max77843-charger.c / max77843_fuelgauge.c
  ├ cypress-mbr-touchkey.c
  └ sound/soc/samsung/zeroflte.c    ★ WM1840 machine driver（含 MICVDD / VoLTE 语音链路）
docs/                   技术文档（60 篇，含 screenshots/ 真实截图）
ucm2/zeroflte/          ALSA UCM2 配置（HiFi.conf / VoiceCall.conf / zeroflte.conf）
rootfs/                 运行时脚本
  ├ headless/           无头模式开关（g9209-headless-on/off）
  ├ zram/               zram 二级压缩 + 每小时重压缩定时器
  └ touch-power/        LDO15 断电复位脚本（断电 2s）
基带-modem/             ★ 基带资料包（现状/硬件/协议链/vendor 改动/坑/调查路线/外部线索）
  └ evidence/           证据：设备探测、固件清单、vendor diff 抽取、TeamNexus 参考实现
tools/                  主机侧工具
  ├ g9209-mkboot.py     BOOT 镜像打包/校验
  ├ g9209-sahara.c      Sahara v2 固件装载器（12 镜像 2.8s）
  ├ g9209-hsic-companion.c  HSIC 侧通道
  ├ g9209-modem-bringup.py  基带流水线编排
  ├ g9209-volte.py      ★ VoLTE / SMS-over-IMS 守护进程（含 RFC 4867 AMR 转换）
  ├ g9209-volte-ctl     CLI 控制
  ├ g9209_mm1.py        ★ ModemManager1 D-Bus 桥接（给 gnome-calls/chatty 用）
  └ mbn_parse.py        MBN 固件解析
upstream/               上游提交材料（arm_arch_timer / exynos-iommu / DECON / DT binding）
firmware/               BCM4358 WiFi 固件
```

---

## 🛠️ 构建（7.4-rc5）

**依赖**：`aarch64-linux-gnu-` 工具链、Python 3、`dtc`、`bc`、`flex`、`bison`

```bash
# 1. 取源码（本仓库不含内核树，见下方"仓库说明"）
cd src && tar xf linux-7.4-rc5.tar.gz          # → src/linux-7.4-rc5-vanilla
cp -a linux-7.4-rc5-vanilla linux-7.4-rc5-g9209

# 2. 应用移植补丁
cd linux-7.4-rc5-g9209 && git apply ../../patches/0001-linux-7.4-rc5-g9209-port.patch

# 3. 配置 + 编译（out-of-tree）
make O=../g9209-inst-build ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- olddefconfig
make O=../g9209-inst-build ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j16 Image modules

# 4. 打包 BOOT 镜像（Image + DTB 塞进 p412 基础镜像的槽位，并自校验 sha1）
python3 tools/g9209-mkboot.py \
  --base boot-images/boot-p412-working.img \
  --image ../g9209-inst-build/arch/arm64/boot/Image \
  --dtb   ../g9209-inst-build/arch/arm64/boot/dts/exynos/exynos7420-zeroflte.dtb \
  --out   out/boot-g9209.img

python3 tools/g9209-mkboot.py --base out/boot-g9209.img --check   # 校验 Samsung sha1
```

**尺寸红线**（超了会被 uniLoader 静默截断）：

| 对象 | 上限 |
|---|---|
| Image | 22,786,056 字节 |
| DTB | 40,960 字节（当前 40,431） |

---

## 📱 刷机

**⚠️ 只刷 BOOT 分区，绝不要碰 BOOTLOADER / PIT / EFS / PARAM / RADIO / m9kefs**

```bash
# 1. 进 Debian（SSH / USB 串口都行），先备份当前 BOOT
dd if=/dev/disk/by-partlabel/BOOT of=/root/boot-backup.img bs=1M count=29

# 2. 刷入 + 回读校验
dd if=boot-g9209.img of=/dev/disk/by-partlabel/BOOT bs=1048576 conv=fsync
sync; dd if=/dev/disk/by-partlabel/BOOT bs=1M count=29 | sha256sum

# 3. 模块（若改过 config，必须一起装）
#    make INSTALL_MOD_PATH=/tmp/modroot modules_install
#    scp 变更的 .ko 到 /lib/modules/7.4.0-rc5-dirty/... 后：depmod -a 7.4.0-rc5-dirty

# 4. 重启
sync; echo b > /proc/sysrq-trigger
```

TWRP 路线：`adb push` + `dd of=/dev/block/by-name/BOOT`，然后进 uniLoader 控制台
`setcmd` → `watchdog arm` → `boot`。

**刷砖恢复**：见 `docs/固件抢救与p409内核-20261109.md`、
`基带-modem/` 里对 RADIO/EFS 的只读约定。

---

## 🖥️ 无头服务器模式

```bash
g9209-headless-on     # 熄屏(backlight 0 + fb blank) + 切断触摸两路供电 + mask gdm3
g9209-headless-off    # 恢复：供电回来 + 重绑 stmfts + 点亮背光 + unmask/start gdm3
```

无头模式下的实测：`MemAvailable` 从 204 MB → **2438 MB**（`Shmem` 1886 MB → 0），电流 ~81 mA。

**为什么需要它**：mutter 的 shmem 泄漏约 30 MB/分钟，图形界面开一小时就吃光内存。
对一台常年插电的服务器来说，**可靠性 > 那点功耗**。

---

## 🐛 已知问题

### 会影响日常使用的

1. **mutter shmem 泄漏** —— 图形界面开约 1 小时吃光 2.9 GiB（约 30 MB/分钟）。
   嫌疑是 panfrost tiler heap 页不可回收。**规避：无头模式**。
2. **充电管理** —— PC USB（SDP 500 mA）下可能净放电，需墙充。
3. **GPU 默认频率** —— devfreq 档位 266/420/544/700 MHz 都在，但默认停在 266 MHz。
   可 `echo 700000000 > /sys/kernel/debug/panfrost-g3d/rate` 锁高频。

### 硬件能力边界

4. **ARM64 HW AF/DBM 不可用** —— 7420 是 ARMv8.0，`ID_AA64MMFR1_EL1.HAFDBS=0`，
   MGLRU 只能走 `look_around()` 回退路径。
5. **`tsp_io` / `tsp_avdd` 仍是占位轨** —— 应改成真正的 S2MPS15 LDO15 / S2MPB02 LDO17
   regulator，让 `stmfts` 的 `power_off/power_on` 有电气意义，不再依赖用户态脚本。
6. **`exynos7420-pcie` remove 会关掉共享时钟，把 UFS 搞崩** —— `sclk_phy_fsys1` 是
   PCIe PHY 与 UFS PHY **共享**的时钟（同 `CMU_FSYS1`）。unbind `157b0000.pcie` 时驱动
   把它 `clk_disable_unprepare()` 掉，UFS PHY 失去参考时钟 → `DME_LINKSTARTUP` 全失败 →
   HBA error → 根分区只读。**在修好之前绝对不要 unbind 这个 PCIe 控制器。**
   详见 `docs/CMU_FSYS1共享时钟-UFS蹭PCIe时钟导致的根分区只读事故-20261210.md`
   （完整因果链 + 三个修复方案 + 复现验证方法）。

### 适配中

7. **摄像头** —— 施工蓝图已完成，P1 高可行，尚未开始编码。
8. **指纹** —— 施工蓝图已完成，P2 中高风险（TZPC 硬锁 + Trustonic 桥接逆向），尚未开始。
9. **双卡 DSDS** —— 双卡零锁识别已通过，但 DSDS 并发驻网未做完整验证。

---

## 📚 文档索引

**60 篇文档，按主题分类。★ = 推荐先看。**

### 基带 / MDM9635（2026-12，最新）

| 文档 | 内容 |
|---|---|
| ★ `docs/基带-MDM9635主线适配完整成功报告-20261209.md` | **主线适配完整成功报告**：5 个 Stage 全链路、7 个决定性根因、拷机数据 |
| ★ `docs/基带-研究结论书-G9209-MDM9635-20261210.md` | **研究结论书**：网络锁 74 条结论、三级签名链、PolicyMan 对比 |
| ★ `docs/音频麦克风与4G-VoLTE通话短信完整适配报告-20261210.md` | **音频 + VoLTE + SMS 完整报告**：含 3 个通话 bug 的根因与修复 |
| `docs/基带-MDM9635适配可行性与调研报告-20261208.md` | 前期可行性调研（32 KB） |
| `docs/基带-MDM9635前期工程方案与寄存器清单-20261208.md` | 寄存器清单 |
| `docs/基带-网络锁-证据链报告-20261209.md` | 网络锁证据链（85 KB，最详细的过程记录） |
| `docs/基带-网络锁解除-实测报告-20261209.md` | 解锁尝试的实测结果 |
| ★ `基带-modem/` 目录 | **基带资料包**：现状 / 硬件协议链 / vendor 改动清单 / 关键坑 / 调查路线 / 外部 Issue 与 TeamNexus 线索 |

### 摄像头 / 指纹（2026-12，适配中）

| 文档 | 内容 |
|---|---|
| ★ `docs/摄像头与指纹主线适配调研与分析报告-20261209.md` | 可行性、瓶颈、优先级、5 项勘误 |
| ★ `docs/摄像头与指纹子系统深度拆解与施工蓝图-20261209.md` | **字节级施工蓝图**：C 结构体、寄存器、状态机、上下电时序 |

### 7.4-rc5 阶段

| 文档 | 内容 |
|---|---|
| ★ `src/linux-7.4-rc5-migration/audit/Z-ROOTCAUSE.md` | **根因总报告**：nokaslr 链、QEMU 复现、被证伪的 6 条旧假设 |
| `src/linux-7.4-rc5-migration/audit/Z-TOUCH-REPOWER.md` | 触摸失效根因与修复（复位时机 + 断电时长） |
| `src/linux-7.4-rc5-migration/audit/Z-HEADLESS-MODE.md` | 无头模式、shmem 泄漏、zram 多级压缩实测 |
| `src/linux-7.4-rc5-migration/audit/Z-PERF-6.6-to-7.4.md` | 6.6→7.4 性能项可用性评估 |
| `docs/交接文档-Linux7.4rc5迁移-20261204.md` | 迁移交接文档（677 行） |
| `docs/上游可提交性评估-20261204.md` | 59 个改动逐项分类 + 维护者清单 |
| `docs/移植交接-G9209-Linux7.4rc5-真机试刷-20261204.md` | 真机试刷记录 |

### WiFi

| 文档 | 内容 |
|---|---|
| `docs/WiFi掉线根治-时钟与MSI双修复-20261110.md` | A 型：时钟持有 + MSI 循环 |
| `docs/掉线根因-WiFi固件hang不是AP隔离-20261110.md` | 固件 hang 分析 |
| `docs/WiFi第二次故障-B型固件挂死与自动恢复-20261117.md` | B 型：MSGBUF 失步 |
| `docs/WiFi第三次故障-CPU热插拔打断MSI-Three故障型总结-20261119.md` | C 型：MSI 亲和性 |
| `docs/WiFi第四型-NM的MAC随机化导致自我断连-20261122.md` | D 型：MAC 随机化 |

### 显示 / GPU / 触摸

`docs/exynos_drm移植-20261020.md`、`docs/TE同步实现-20261024.md`、
`docs/背光控制实现方案-20261023.md`、`docs/GPU加速-20261020.md`、
`docs/GPU-DVFS实现方案-20261023.md`、`docs/EINT中断修复与触控性能-20261021.md`、
`docs/触摸边缘问题调研-20261021.md`

### 启动链 / 刷机 / 救援

`docs/boot镜像打包工具与uniLoader剖析-20261117.md`、
`docs/固件抢救与p409内核-20261109.md`、`docs/充电控制-20261020.md`、
`docs/电池驱动移植-20261020.md`

### 6.6 阶段历史

`docs/systemd根因与PID1修复-20261019.md`、`docs/systemd启动失败分析-20261019.md`、
`docs/定时器异常分析-20261019.md`、`docs/Debian与GNOME移植-20261019.md`、
`docs/死区不存在-CMU启用-20261024.md`、`docs/可行性研究-6.6上跑安卓-20261106.md`

### 避坑记录

`docs/避坑-OSK输入法切换崩桌面-20261106.md`、`docs/避坑-IBus输入法切换崩溃-20261023.md`、
`docs/避坑-Electron-render-node-EPERM-20261023.md`、`docs/避坑-Electron应用崩溃桌面-20261023.md`、
`docs/避坑-窗口闪烁-dma-buf隐式同步缺失-20261025.md`

### 运维 / 调优

`docs/服务器化调优-20261106.md`、`docs/工具-硬件体检脚本-20261108.md`

---

## 📝 仓库说明（哪些没进仓库）

内核源码树、编译产物、以及**大体积的逆向采集数据**不进仓库（`.gitignore` 已注明）：

| 排除项 | 体积 | 重建方式 |
|---|---|---|
| `src/linux-*`、`src/g9209-inst*` | 各 1.4–1.8 GB | 见"构建"第 1 步 + 打补丁 |
| `boot-images/*.img` | 29 MB × N | `tools/g9209-mkboot.py --base ... --image ... --dtb ...` |
| `artifacts/**/Image*` | ~22 MB | 重新编译 |
| `src/linux-7.4-rc5-migration/{work,gpu-flash,*.zip}` | 148/40/67 MB | 历史工作区 |
| `基带-modem/fw/` | 67 MB | RADIO 分区固件副本，`mount -o ro` 重新取 |
| `基带-modem/fw-dl/` | 1.6 GB | 固件下载逆向素材，需重新上机采集 |
| `基带-modem/analysis-*/` | 519 MB | diag/efs/uim 分析产物（**含 IMEI/NV**，故不入库） |
| `基带-modem/overlay-g9200-*/` | 176 MB | 别的机型原厂固件（**有版权风险**） |
| `backups/` | 117 MB | 分区备份（可能含 EFS/IMEI） |
| `tools/` 下 ELF 产物、`__pycache__` | ~1.3 MB | 源码在，用 `aarch64-linux-gnu-gcc` 重建 |

**二进制办公文档**（`*.docx` / `*.doc` / `*.pptx` / `*.xlsx`）也不入库 ——
GitHub 不能预览、无法 diff、每次修订产生完整新 blob。仓库里以同名 `.md` 为准。

---

## 🙏 致谢

- **uniLoader** — 裸机 loader 框架（<https://github.com/ivoszbg/uniLoader>）
- **postmarketOS / exynos7420 社区** — 早期 Exynos7420 移植经验
- **TeamNexus** — MDM9x35 的 PCIe/MHI/ESOC 实现（`android_kernel_samsung_exynos7420`），
  为基带工作提供了关键参考（详见 `基带-modem/07-外部Issue与TeamNexus线索.md`）
- **Linux mainline** — arm_arch_timer / panfrost / exynos-drm / max77843 / mhi / rmnet / zram
- **Debian / GNOME / PipeWire / GStreamer / libqmi / ModemManager** — 用户态全部现成

---

## ⚖️ 许可

- 内核补丁 / 驱动源码：**GPL-2.0**（Linux 内核要求）
- 文档：**CC BY-SA 4.0**
- uniLoader 补丁：遵循 uniLoader 原许可
- `tools/` 下的独立工具：**GPL-2.0**（与内核驱动配套）

---

**⚠️ 免责声明**：刷机有风险，操作需谨慎。本项目仅供学习和研究使用。
**基带相关操作（RADIO / EFS / m9kefs / PARAM 分区）绝对不要写入** ——
EFS 内含 IMEI 等设备身份信息，写坏不可恢复。
