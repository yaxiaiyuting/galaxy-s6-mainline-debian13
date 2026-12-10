#!/bin/bash
# G9209 WiFi PCIe1 stability tuning:
# 1. Disable ASPM L1 on 0000:01:00.0 (Exynos 7420 PCIe1 L1 exit deadlock -> DBI/CFG 0xffffffff)
# 2. Keep Root Port 0000:00:00.0 and Endpoint 0000:01:00.0 runtime PM permanently ON
# 3. Route WiFi PCIe1 IRQ (GIC SPI 205 = hwirq 237) to CPU 2 (off CPU 0, isolating from TrustZone t-base)
set -u
[ -w /sys/bus/pci/devices/0000:01:00.0/link/l1_aspm ] && echo 0 > /sys/bus/pci/devices/0000:01:00.0/link/l1_aspm
[ -w /sys/bus/pci/devices/0000:01:00.0/link/clkpm ] && echo 0 > /sys/bus/pci/devices/0000:01:00.0/link/clkpm
[ -w /sys/bus/pci/devices/0000:00:00.0/power/control ] && echo on > /sys/bus/pci/devices/0000:00:00.0/power/control
[ -w /sys/bus/pci/devices/0000:01:00.0/power/control ] && echo on > /sys/bus/pci/devices/0000:01:00.0/power/control
IRQ=$(awk '/GIC-0 +237 .*exynos7420-pcie/ {gsub(":", "", $1); print $1; exit}' /proc/interrupts)
if [ -n "${IRQ:-}" ] && [ -w "/proc/irq/$IRQ/smp_affinity_list" ]; then
    echo 2 > "/proc/irq/$IRQ/smp_affinity_list"
fi
echo "g9209-wifi-pcie-tune: l1_aspm=$(cat /sys/bus/pci/devices/0000:01:00.0/link/l1_aspm 2>/dev/null) irq=${IRQ:-?} affinity=$(cat /proc/irq/${IRQ:-0}/effective_affinity_list 2>/dev/null)"
