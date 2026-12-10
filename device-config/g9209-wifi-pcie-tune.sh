#!/bin/bash
# G9209 WiFi PCIe1 稳定性调优
#
# 背景（2026-12-11 三路取证后的结论）：
#   故障现象不是"固件 MSGBUF 失步"，而是 PCIe0 控制器（WiFi 那一侧，bus 0000）
#   的 DBI 寄存器域整体读回 0xffffffff —— 主机侧观测通道本身死了。
#   决定性证据：
#     setpci -s 0000:01:00.0 00.l  → ffffffff   (端点)
#     setpci -s 0000:00:00.0 00.l  → ffffffff   (根端口)
#     setpci -s 0001:01:00.0 00.l  → a574144d   (modem 对照组，正常)
#
#   已知诱因：Exynos 7420 PCIe1 的 ASPM L1 exit deadlock。
#
# 本脚本做四件事：
#   1. 端点/根端口 ASPM L1 + clkpm 关闭（sysfs 层）
#   2. 再在 **LnkCtl 寄存器层**把 ASPM 关死（sysfs 关不彻底时的兜底）
#   3. 根端口与端点的 runtime PM 永久 ON
#   4. 把 brcmf 的**真实 MSI 中断**（DW-PCI-MSI-0000:01:00.0，如 IRQ 58）
#      和它的 GIC 父中断（exynos7420-pcie，如 IRQ 47）都迁到 CPU 2，
#      远离 TrustZone mc_fastcall（硬绑 CPU 0）
#
# ⚠️ 2026-12-11 更正：旧版只调 IRQ 47（GIC 父中断），对 WiFi 无意义 ——
#    brcmf 实际用的是 MSI 中断（IRQ 58）。两个都要调。
set -u

EP=0000:01:00.0
RP=0000:00:00.0
CPU=2
log() { echo "g9209-wifi-pcie-tune: $*"; }

# ── 1. sysfs 层关 ASPM ──────────────────────────────────────
for d in "$EP" "$RP"; do
    for f in l1_aspm l0s_aspm clkpm; do
        p="/sys/bus/pci/devices/$d/link/$f"
        [ -w "$p" ] && echo 0 > "$p" 2>/dev/null
    done
done

# ── 2. 寄存器层关 ASPM（LnkCtl bit[1:0] = 0）───────────────
#     sysfs 的 l1_aspm 只改内核的 ASPM 策略，某些情况下 LnkCtl 会被
#     端点/固件重新打开。这里直接写寄存器兜底。
aspm_off_reg() {
    local dev="$1" cap lnkctl
    cap=$(setpci -s "$dev" 34.b 2>/dev/null)
    [ -z "$cap" ] && return 1
    cap=$((0x$cap))
    [ "$cap" -eq 0 ] && return 1
    lnkctl=$(setpci -s "$dev" $((cap + 0x10)).w 2>/dev/null)
    [ -z "$lnkctl" ] && return 1
    # 清 bit[1:0]（ASPM Control），其余位保留
    setpci -s "$dev" $((cap + 0x10)).w=$(( (0x$lnkctl & ~0x3) )) 2>/dev/null || return 1
    local now
    now=$(setpci -s "$dev" $((cap + 0x10)).w 2>/dev/null)
    log "$dev LnkCtl: 0x$lnkctl -> 0x$now (ASPM=$((0x$now & 3)))"
}
aspm_off_reg "$RP"
aspm_off_reg "$EP"

# ── 3. runtime PM 永久 ON ──────────────────────────────────
for d in "$RP" "$EP"; do
    p="/sys/bus/pci/devices/$d/power/control"
    [ -w "$p" ] && echo on > "$p" 2>/dev/null
done

# ── 4. 中断亲和性：MSI + GIC 父中断都迁 ────────────────────
# 找 brcmf 的真实 MSI 中断号（名字里带 brcmf_pcie_intr）
MSI_IRQ=$(awk '/brcmf_pcie_intr/ {gsub(":", "", $1); print $1; exit}' /proc/interrupts)
# 找 GIC 父中断（exynos7420-pcie 的 Level 中断）
PARENT_IRQ=$(awk '/exynos7420-pcie/ && /GIC/ {gsub(":", "", $1); print $1; exit}' /proc/interrupts)

for irq in ${MSI_IRQ:-} ${PARENT_IRQ:-}; do
    p="/proc/irq/$irq/smp_affinity_list"
    if [ -w "$p" ]; then
        echo "$CPU" > "$p" 2>/dev/null && log "IRQ $irq -> CPU $CPU"
    fi
done

# ── 5. 汇总输出 ────────────────────────────────────────────
log "l1_aspm=$(cat /sys/bus/pci/devices/$EP/link/l1_aspm 2>/dev/null)" \
    "clkpm=$(cat /sys/bus/pci/devices/$EP/link/clkpm 2>/dev/null)" \
    "msi_irq=${MSI_IRQ:-?}" "parent_irq=${PARENT_IRQ:-?}" \
    "ep_pm=$(cat /sys/bus/pci/devices/$EP/power/control 2>/dev/null)" \
    "rp_pm=$(cat /sys/bus/pci/devices/$RP/power/control 2>/dev/null)"
