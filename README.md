# Samsung Galaxy S6 (SM-G9209 / zeroflte) — Mainline Linux 7.4-rc5 + Debian 13

把 **Samsung Galaxy S6（Exynos7420）** 从 Android 移植到 **mainline Linux 7.4-rc5 + Debian 13 (trixie) + GNOME 48 / Wayland**。

**当前状态：能开机、能进 GNOME 桌面、触摸可用、GPU/WiFi/充电齐全，也可以切成无头服务器模式长期跑。**

> 这个仓库记录的是 **7.4-rc5 阶段**的状态。6.6 阶段的移植经验（十道坎）保留在下方，仍然有效。

---

## 📊 当前状态

| 功能 | 状态 | 说明 |
|---|---|---|
| **启动链** | ✅ | S-Boot → uniLoader（裸机）→ mainline Image（BOOT 分区） |
| **内核** | ✅ | **7.4.0-rc5-dirty**，源码树相对 vanilla 有 73 个文件差异 |
| **8 核 SMP** | ✅ | 4×Cortex-A57 @2.1GHz + 4×Cortex-A53 @1.4GHz，`schedutil` 调频 |
| **定时器** | ✅ | CNTVOFF_EL2 workaround（用 CNTPCT） |
| **UFS** | ✅ | 32GB，`/dev/sda20` 挂 Debian 根；7.4 起 `ufs-exynos` 拿到 clk gating 能力 |
| **显示** | ✅ | **移植版 `exynos7_drm_decon.c`**（DECON + DSIM，i80 + TE 同步），`/dev/dri/card1` |
| **GPU** | ✅ | panfrost，Mali-T760，devfreq 档位 266/420/544/700 MHz |
| **触摸** | ✅ | STMFTS，需用户态 LDO15 断电复位（见下文） |
| **触摸按键** | ✅ | mbr-touchkey（Cypress，fw 0x0d） |
| **WiFi** | ✅ | BCM4358 over PCIe（自写 701 行 PCIe host 驱动），5GHz / 802.11ac |
| **电池/充电** | ✅ | MAX77843 fuel gauge + 可控 charger（写保护解锁 + readback 校验） |
| **Debian 13** | ✅ | 13.8，glibc 2.41，systemd 257.13，GTK4 4.18.6 |
| **GNOME 48** | ✅ | gnome-shell 48.7 + mutter 48.7 + Mesa 25.0.7，**Wayland** 会话 |
| **无头模式** | ✅ | `g9209-headless-on/off`：熄屏 + 触摸断电 + 停合成器 |
| **zram 多级压缩** | ✅ | 主 lz4 + 二级 lz4hc，冷页重压缩实测 −20.5% |

---

## 🔥 7.4-rc5 阶段的核心发现

### 1. `nokaslr` 静静打死 PID 1（最坑的一个）

**症状**：内核看起来"启动到 0.39 秒就冻住"，屏幕停在最后一条 `IOMMU: platform_driver_register ret=0`，WiFi/SSH 永远不上线；每 10 秒无限重启。

**根因链**：

```
7.4 删掉了 nokaslr 的消费者
  arch/arm64/kernel/idreg-override.c 里 6.6 还有 early_param("nokaslr", parse_nokaslr)
  7.4 只剩一张只读 alias 表（:262），__parse_cmdline() 不再改写/删除该 token
  ↓
裸参数 nokaslr 落入 unknown_bootoption() → argv_init[1]
  ↓
initramfs 的 /init 第一句：if (argc != 1 || getpid() != 1) return 2;
  ↓
PID 1 以 status 2 退出 → kernel/exit.c panic("Attempted to kill init! ...")
  ↓
panic=10 → 无限重启
```

设备上的证据（uniLoader 开机时会打印上次启动的 DSH 记录）：

```
[diagrec] build=18ee23f03ad37629 seq=2232 stage=...9999
          text: Attempted to kill init! exitcode=0x00000200
```

**复现与修复**：QEMU 上可以字节级复现（同一个真实 initramfs）：

```bash
qemu-system-aarch64 -M virt -cpu max -smp 2 -m 2048 -nographic -no-reboot \
  -kernel Image -initrd initramfs.cpio \
  -append "console=ttyAMA0 earlycon=pl011,mmio32,0x9000000 loglevel=8 nokaslr panic=-1"
# → Kernel panic - not syncing: Attempted to kill init! exitcode=0x00000200
```

修法一行（`init/main.c` 的 `run_init_process()`，与 `rdinit_setup()` 同语义）：

```c
argv_init[0] = init_filename;
argv_init[1] = NULL;   /* 清掉 unknown_bootoption() 塞进来的裸参数，保证 argc==1 */
```

> 注意：7.4 里 `CONFIG_CMDLINE_BOOL/EXTEND/FORCE` 这组 Kconfig **已经不存在**（`.config` 里那些是 6.6 遗留的孤儿符号），arm64 的命令行选择搬到了 `pi/idreg-override.c`。所以不要试图靠 Kconfig 修这个问题。

### 2. 触摸：必须在**显示驱动起来之后**断电复位，且断电要 2 秒

本板**没有触摸复位脚**，`tsp_io`/`tsp_avdd` 在 DTS 里是 `regulator-fixed + always-on` 的**占位轨** ⇒ `stmfts` 的 `power_off/power_on` 在电气上是空操作。唯一能复位芯片的办法是切 LDO15（S2MPS15 @ i2c `0x66` reg `0x42`，`0x3c` 关 / `0xee` 开，tsp_io 1.85V）。

两个关键条件：

1. **时机**：`exynos-drm/DECON` 约在 4.0 s 初始化面板，会把触摸控制器弄哑。原来的 `g9209-touch-power.service` 在开机 1~2 s 就跑复位 —— 等于白做。现在新增 `g9209-touch-repower.service`：**等 `/dev/dri/card1` 出现后再等 3 秒**才复位。
2. **断电时长**：脚本原本 `sleep 0.3` 不够，实测 **2 s** 才稳定（0.3 s 时 2 次里失败 1 次）。

修复后的实测：40 秒触摸 → **11,067 个 input 事件**，`stmfts_irq` 与手指同步 +389/+413/+419/+419。

### 3. 内存：mutter 的 shmem 无界增长（约 30 MB/分钟）

截图里 `Memory: 2.74 GiB / 2.88 GiB (95%)` 看着像 GNOME 太胖，**其实不是**：

| 观测 | 数值 |
|---|---|
| GNOME 全家桶 RSS 合计 | 仅 **125 MB**（`top` 里完全看不出来） |
| `/proc/meminfo` 的 `Shmem` | **1887 MB** ← 元凶 |
| `/dev/shm` + `/tmp` + `/run` | 合计仅 ~14 MB |
| `dma_buf/bufinfo` | 3 个，最大 33 MB，挂在 `13930000.decon` |

刚启动 shell 时 `Shmem` 只有 71 MB，跑 1 小时涨到 1887 MB（**~30 MB/分钟**，只在有画面活动时涨）。停掉合成器后立刻归 0，`MemAvailable` 从 204 MB → **2438 MB**。

**嫌疑路径**：panfrost 的 tiler heap —— `panfrost_mmu.c` 对 heap 页 `mapping_set_unevictable()`、`heap_rss_size` 只加不减，而 `drm_gem_shmem_is_purgeable()` 要求 `shmem->sgt` 非空（heap 走 `bo->sgts`），shrinker 永远回收不了。验证工具已确认可用：

```bash
cat /sys/kernel/debug/dri/128/gems     # panfrost minor=128，看 Total resident
grep Shmem /proc/meminfo
```

判据：`Total resident` 增量 ≈ `Shmem` 增量 → 泄漏对象是 panfrost BO。详见 `audit/Z-HEADLESS-MODE.md`。

### 4. 便宜的提速（都不改代码，改配置即可）

| 项 | 改动 | 实测收益 |
|---|---|---|
| **CPU 调频** | `CONFIG_CPU_FREQ_DEFAULT_GOV_POWERSAVE=y` → 运行期切 `schedutil` | A57 **1.2→2.1 GHz**（+75%），A53 1.0→1.4 GHz（+40%） |
| **mTHP** | 全局 `always`(2 MiB) → `madvise`，只给 64/128 kB 开 `always`，2 MiB 设 `never` | 512 MiB 匿名分配得到 `AnonHugePages=266240 kB`，且不再有 2 MiB 的 RSS 膨胀 |
| **zram 二级压缩** | `recomp_algorithm` 注册 `lz4hc`(prio 1) + 每小时 `type=huge_idle` 重压缩 | 压缩后占用 274.4 → **218.2 MiB**（**−20.5%**，1.34 GiB 换出数据） |
| **PSI / MGLRU / SCHED_CLUSTER / HW_AFDBM** | 内核配置打开 | 2.9 GiB + zram 场景下回收策略改善；7420 是 ARMv8.0（`HAFDBS=0`），AF/DBM 不生效，MGLRU 走 `look_around()` 回退路径 |

> zram 的坑：二级压缩器**必须在 `disksize` 之前注册**，`init_done` 之后写 `recomp_algorithm` 直接 `-EBUSY`；`recompress` 在 `comps[prio]` 为空时返回 `-EINVAL`。

### 5. Debian 12 → 13 升级踩到的两个坑

1. **`grub-mkconfig` 挂死**：`/etc/kernel/postrm.d/zz-update-grub` 在内核包后处理时卡住（本板根本不用 GRUB）。处理：`chmod -x` 掉 `postinst.d/zz-update-grub` 与 `postrm.d/zz-update-grub`。
2. **`gdm3` 根本 disable 不掉**：它是 `UnitFileState=static` 的单元，还被 `g9209-powerkey.service`、`g9209-cpu-idle-v2.service` 通过 `WantedBy` 拉起 ⇒ `systemctl disable gdm3` 只删了 `display-manager.service` 这条别名链，重启后图形会话照样回来、shmem 泄漏跟着复活。正确做法是 **mask**：

```bash
systemctl mask gdm3.service display-manager.service
```

---

## 🕰️ 6.6 阶段的十道坎（历史，仍然有效）

<details>
<summary>展开查看</summary>

### 1. CNTVOFF_EL2 未初始化 —— 定时器全崩

**症状**：printk 时间戳乱跳（启动 6 秒显示 4954 秒）、`nohz` 模式挂死、`clock_settime` 卡死、RCU 8 核全 stall。

**根因**：本板内核在 **EL1** 启动，arm64 启动协议要求固件初始化 `CNTVOFF_EL2`（每核虚拟计数器偏移），但 S-Boot 没做。主线 6.6 在 EL1 下强制用 CNTVCT → 每核读到不同时间。

**修复**：`drivers/clocksource/arm_arch_timer.c` 的 `ool_workarounds[]` 加一条改用 `arch_counter_get_cntpct`，配合 DT 属性 `arm,cpu-registers-not-fw-configured;`。

### 2. PID 1 handover —— systemd 无法启动

initramfs 的 `/init` 是 PID 1，它 fork 出的 `rc` 调 `switch_root` 会因 `getpid() != 1` 被拒。修复（`bringup/`）：rc 把目标写进 `/tmp/dsh-handover` 然后 `exit 88`，`/init`（pmsg-init）收到 88 后自己 `execv("/bin/switch_root", ...)`。

### 3. 显示：6.6 阶段靠 simpledrm 绕开 DECON（7.4 已改为移植 exynos-drm）

6.6 阶段 S-Boot 已把 DECON/DSIM/panel 初始化好并持续扫描 `0xe2a00000`，所以当时**完全不碰** DECON/DSIM/CMU_DISP 寄存器，用 mainline `simpledrm` + 汇编优化的 XRGB→ARGB 转换就能上屏。

**7.4 阶段这条结论已被取代**：现在用移植版 `exynos7_drm_decon.c`（1744 行）驱动 DECON/DSIM，`/dev/dri/card1` 是真正的 KMS 设备，`DSH-DPMS: atomic_enable/enable CRTC41` 正常工作。

### 4. WiFi（BCM4358 over PCIe）

自写 701 行 Exynos7420 PCIe host 驱动；固件内建（`CONFIG_EXTRA_FIRMWARE`，7.112.53.12）。坑：中断上下文访问未上电 IP 会 panic。

### 5. GPU（panfrost）—— 电源域不能断电

gnome-shell 起来后关 panfrost 的 perfcnt fd → runtime resume → 读 `0x14AC0000` → **SError panic**。根因是 genpd 用通用 `samsung,exynos5433-pd` 断电，但 resume 缺 vendor 的 G3D 上电序列。修复：DTS 里给 `&gpu` **不挂 `power-domains`**（靠 `pd_ignore_unused` 保持上电）。

### 6. 电池驱动 —— `power_supply` 的 `drv_data` 陷阱

`devm_power_supply_register(dev, desc, NULL)` ⇒ `power_supply_get_drvdata()` 返回 NULL ⇒ `get_property` 里 NULL 解引用。必须传 `struct power_supply_config { .drv_data = chg }`。

### 7. 硬件 I2C 门控不可控 → 改用 i2c-gpio

MAX77843 在 `hsi2c_1`（`0x13650000`），CMU_PERIC0 门控被 S-Boot 关着，一访问就 AXI 静默挂死。改用 `i2c-gpio` 位翻转（`gpd2-2`=SDA、`gpd2-3`=SCL）。

### 8. 主线上电后充电根本没开（CHG_EN=0）

S-Boot 给 Android 启动时 vendor charger 驱动会写 `CHG_CNFG_00=0x05`（CHG_EN=1），uniLoader 和主线都不碰 charger ⇒ Linux 拿到的是 `0x04`（充电关闭）。修复：解锁写保护 + 按序写（限流 → 快充 → 浮充 → **最后** CHG_EN）+ readback 校验，sysfs `charge_ctrl` 一次性命令，默认只读。

**⚠️ PC USB 口是 SDP（500mA 上限）**，2K 屏 + WiFi + GPU 负载可能超过它 ⇒ 要用墙充（DCP）才真充得进去。

### 9. 启动时串口终端卡住几十秒（rc 日志阻塞）

`rc` 的 `dsh_log()` 同时写 `/dev/ttyGS0` 和 `/dev/console`，而后者**就是** ttyGS0（bootargs `console=tty0 console=ttyGS0`）⇒ 同一行写两遍；宿主机没在读时 USB 流控让 `write()` 阻塞。修复：单目标 + 后台写 `{ echo ...; } &`。

### 10. 其他

- 8 核在 6.6 阶段必须 `nohz=off`（tickless idle 会让 CPU 睡死，根因也是 CNTVOFF）
- `systemd.log_level=debug` 会把启动拖慢 10 倍（USB 串口 115200 是瓶颈）
- 别给宿主机 USB 开 autosuspend

</details>

---

## 📦 目录结构

```
patches/                内核补丁（6.6 阶段完整补丁 + 按子系统拆分）
loader/                 uniLoader 补丁（裸机 loader + USB 控制台 + 看门狗）
bringup/                initramfs 相关（rc / pmsg-init.c / 构建脚本）
configs/                内核配置
device-config/          板级配置与踩坑记录
docs/                   技术文档（含 screenshots/ 真实截图）
rootfs/                 运行时脚本
  ├── headless/         无头模式开关（g9209-headless-on/off）
  ├── zram/             zram 二级压缩设置 + 每小时重压缩定时器
  └── touch-power/      LDO15 断电复位脚本（断电 2s）
artifacts/              各阶段的补丁 / 配置快照 / 构建日志 / 验证脚本
  └── stage2-kconfig/   PSI/MGLRU/zram multi-comp 等配置改动
src/                    迁移工作区
  └── linux-7.4-rc5-migration/audit/   ★ 7.4 阶段全部审计文档
tools/                  主机侧工具（含 g9209-mkboot.py 打包/校验）
upstream/               上游提交材料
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
cd linux-7.4-rc5-g9209 && git apply ../../patches/0001-linux-7.4-rc5-g9209-full.patch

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

**⚠️ 只刷 BOOT 分区，绝不要碰 BOOTLOADER / PIT / EFS / PARAM**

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

TWRP 路线：`adb push` + `dd of=/dev/block/by-name/BOOT`，然后进 uniLoader 控制台 `setcmd` → `watchdog arm` → `boot`。

---

## 🖥️ 无头服务器模式

```bash
g9209-headless-on     # 熄屏(backlight 0 + fb blank) + 切断触摸两路供电 + mask gdm3
g9209-headless-off    # 恢复：供电回来 + 重绑 stmfts + 点亮背光 + unmask/start gdm3
```

无头模式下的实测：`MemAvailable` 从 204 MB → **2438 MB**（`Shmem` 1886 MB → 0），电流 ~81 mA。

---

## 🐛 已知问题

1. **mutter shmem 泄漏**（最重要）—— 图形界面开约 1 小时吃光 2.9 GiB 内存，约 30 MB/分钟。嫌疑是 panfrost tiler heap 页不可回收。当前规避：用无头模式。
2. **GPU 频率** —— devfreq 档位 266/420/544/700 MHz 都在，但默认停在 266 MHz（`simple_ondemand` + PLL 安全变频策略）。可 `echo 700000000 > /sys/kernel/debug/panfrost-g3d/rate` 锁高频。
3. **ARM64 HW AF/DBM 不可用** —— 7420 是 ARMv8.0，`ID_AA64MMFR1_EL1.HAFDBS=0`，MGLRU 只能走 `look_around()` 回退路径。
4. **tsp_io / tsp_avdd 仍是占位轨** —— 应改成真正的 S2MPS15 LDO15 / S2MPB02 LDO17 regulator，让 `stmfts` 的 power_off/power_on 有电气意义，不再依赖用户态脚本。
5. **充电管理** —— PC USB（SDP 500mA）下可能净放电，需墙充。
6. **指纹** —— **不可移植**：Synaptics VFS7xxx 的采集/匹配全在 Trustonic MobiCore trustlet 里，且 SPI4 的 pinmux/时钟门控在本板 AXI 死区（`0x14C00000–0x14CE0000`），写就挂死。结论：TEE-only peripheral, not supportable。
7. **多摄/传感器** —— 未移植。

---

## 📚 文档索引

### 7.4 阶段（★ 推荐先看）

| 文档 | 内容 |
|---|---|
| `src/linux-7.4-rc5-migration/audit/Z-ROOTCAUSE.md` | **根因总报告**：nokaslr 链、QEMU 复现、被证伪的 6 条旧假设、双镜像交付 |
| `src/linux-7.4-rc5-migration/audit/Z-TOUCH-REPOWER.md` | 触摸失效根因与修复（复位时机 + 断电时长） |
| `src/linux-7.4-rc5-migration/audit/Z-HEADLESS-MODE.md` | 无头模式、shmem 泄漏实测、zram 多级压缩实测 |
| `src/linux-7.4-rc5-migration/audit/Z-PERF-6.6-to-7.4.md` | 6.6→7.4 性能项在本机的可用性评估（含"硬件不支持"清单） |
| `audit/A1..A3, B1, B2, C-plan` | 五路并行审计原始报告（约 4000 行） |

### 6.6 阶段

`docs/定时器异常分析-20261019.md`、`docs/WiFi联网-20261019.md`、`docs/GPU加速-20261020.md`、
`docs/电池驱动移植-20261020.md`、`docs/systemd根因与PID1修复-20261019.md`、
`docs/充电控制-20261020.md`、`docs/exynos_drm移植-20261020.md`、`docs/指纹移植调研-20261020.md` 等。

---

## 📝 仓库说明（哪些没进仓库）

内核源码树和编译产物不进仓库（`.gitignore` 已注明），需要时按下表重建：

| 排除项 | 体积 | 重建方式 |
|---|---|---|
| `src/linux-*`、`src/g9209-inst*` | 各 1.4–1.8 GB | 见"构建"第 1 步 + 打补丁 |
| `boot-images/*.img` | 29 MB × N | `tools/g9209-mkboot.py --base ... --image ... --dtb ...` |
| `artifacts/**/Image*` | ~22 MB | 重新编译 |
| `src/linux-7.4-rc5-migration/{work,gpu-flash,*.zip}` | 148/40/67 MB | 历史工作区，不入库 |

---

## 🙏 致谢

- **uniLoader** — 裸机 loader 框架（https://github.com/ivoszbg/uniLoader）
- **postmarketOS / exynos7420 社区** — 早期 Exynos7420 移植经验
- **Linux mainline** — arm_arch_timer / panfrost / exynos-drm / max77843 / zram 多级压缩

---

## ⚖️ 许可

- 内核补丁：**GPL-2.0**（Linux 内核要求）
- 文档：**CC BY-SA 4.0**
- uniLoader 补丁：遵循 uniLoader 原许可

---

**⚠️ 免责声明**：刷机有风险，操作需谨慎。本项目仅供学习和研究使用。
