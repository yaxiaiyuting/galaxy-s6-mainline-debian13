#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Compile the actual candidate functions on the host against mock MMIO and VB2.
set -euo pipefail
[[ $# == 1 ]] || { echo "usage: $0 patched-exynos7420-cam.c" >&2; exit 2; }
root=$(realpath "$(dirname "$0")")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
grep '^#define ' "$1" > "$work/registers.h"
for name in cam_slot_queue cam_finish_frame cam_irq cam_flite_reset cam_rear_clocks \
            cam_check_phy_state cam_phy_enable cam_receiver_enable \
            cam_csi_start cam_csi_stop cam_prepare_rear cam_check_packets \
            cam_rear_mmu_idle cam_set_mmu cam_restore_mmu cam_rear_dma_mapping \
            cam_rear_dma_span cam_rear_check cam_hw_stop; do
    sed -n "/^static .* $name(/,/^}$/p" "$1" >> "$work/functions.h"
done
"${HOSTCC:-cc}" -std=gnu11 -O2 -Wall -Wextra -Werror -Wno-unused-parameter \
    -Wno-sign-compare -I"$work" "$root/test-receiver.c" -o "$work/test-receiver"
"$work/test-receiver"
for name in lens_read lens_write ois_write g9209_ois_stop g9209_ois_enable g9209_focus g9209_lens_test; do
    sed -n "/^\(static \)\?int $name(/,/^}$/p" "$root/../../drivers/camera/g9209-camera-board.c" \
        >> "$work/lens.h"
done
"${HOSTCC:-cc}" -std=gnu11 -O2 -Wall -Wextra -Werror -I"$work" "$root/test-lens.c" -o "$work/test-lens"
"$work/test-lens"
