# 基带（Modem）资料包 —— 供 Gemini 接手

整理时间：2026-12-08
设备：Samsung SM-G9209（zeroflte / Exynos 7420），当前内核 **7.4.0-rc5-dirty**

---

## 三十秒速览

```
基带芯片:  **Qualcomm MDM9635**（不是三星 Shannon）
连接方式:  HSIC（USB 类）+ PCIe ch0 @ 0x10ee0000 + MHI 协议
固件:      RADIO 分区的 FAT16 文件系统里，11 个 .mbn，共 67 MB
启动方式:  **flashless boot** —— 主机逐块灌入 11 个镜像，实测 **250~300 秒**
现状:      mainline 侧**零驱动**，既没有 MHI 也没有 ESOC，也没有 modem_if
固件完整:  ✓ 全在 RADIO 分区里（已只读挂载确认，见 evidence/）
```

---

## 文档导航

| 文件 | 内容 |
|---|---|
| **01-现状与结论.md** | mainline 有什么/没什么、为什么做不了、可行性判断 |
| **02-硬件与协议链.md** | MDM9635、HSIC、PCIe ch0、MHI、固件清单与启动顺序 |
| **03-vendor改动清单.md** | LOS20 时代对 vendor 内核的 21 个文件改动（**最重要的参考**） |
| **04-关键坑与已知问题.md** | 踩过的坑：cp2ap_wake 打断 PBL、900s 超时、BAR0=0 等 |
| **05-设备实测数据.md** | 分区布局、固件清单、config、DTS 现状（全部实测） |
| **06-给Gemini的调查路线.md** | 建议的推进顺序与最小验证点 |
| `evidence/` | 原始证据：vendor diff（1689 行）、设备探测、固件清单、**TeamNexus 的 pci-exynos.c 参考实现** |

---

## 最重要的三个文件（如果只看三样）

1. **`evidence/vendor-kernel-modem-hunks.diff`**（1689 行）
   —— 从 LOS20 保留的 `kernel_samsung_universal7420_.diff` 里抽出的全部 modem 相关 hunk，
   涉及 21 个文件（MHI 9 个、ESOC 3 个、PCIe 2 个、subsystem_restart、defconfig 等）

2. **`evidence/radio-partition-contents.txt`**
   —— RADIO 分区的完整固件清单 + 推断的 flashless boot 顺序

3. **`04-关键坑与已知问题.md`**
   —— vendor 团队用 panic 换来的经验，能省掉 Gemini 几周的试错

---

## 一句话背景

这台机器（SM-G9209）已经被我们改造为跑 **mainline Linux + Debian** 的无头服务器
（WiFi / GPU / 显示 / 触摸 / UFS / 充电全部工作，见 `../docs/`）。

**但基带从未移植过** —— mainline 里既没有 Qualcomm MHI 驱动，也没有三星的 ESOC，
更没有 vendor 那套 `modem_if`。所以目前：**不能打电话、不能收发短信、没有移动数据、SIM 卡无响应**。

**好消息**：modem 的完整固件在 RADIO 分区里，硬件链路（HSIC + PCIe ch0）也在，
而且我们有一份 LOS20 时代对 vendor 内核的**完整改动记录** —— 这是最有价值的起点。

**坏消息**：这不是"移植一个驱动"的活，是"从零复刻 Qualcomm modem 引导 + MHI 协议栈"。
详见 `01-现状与结论.md` 的工作量评估。

---

## 使用约定

- 本目录所有材料均为**只读参考**，不要在这里改代码
- 设备上的 RADIO / EFS / m9kefs 分区**绝对不要写入**（写错 = 基带永久损坏，EFS 里有 IMEI）
- 需要上机实验时，先读 `04-关键坑与已知问题.md` 的"绝对不要做的事"
- 参考实现都在 vendor 内核里（3.10），本仓库没有 vendor 内核源码全量，只有 diff
  —— 拿全量源码见 `06-给Gemini的调查路线.md` §0
