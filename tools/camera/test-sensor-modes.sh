#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
[[ $# == 1 ]] || { echo "usage: $0 patched-s5k4e6.c" >&2; exit 2; }
root=$(realpath "$(dirname "$0")")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
for source in "$1" "$root/../../drivers/camera/s5k2p2.c"; do
    sed -n -E '/^#define S5K(4E6|2P2)_(MBUS_CODE|EXPOSURE_MARGIN|EXPOSURE_DEFAULT)[[:space:]]/p
        /^struct s5k(4e6|2p2)_mode \{/,/^};/p
        /^static const struct s5k(4e6|2p2)_mode .*_modes\[\]/,/^};/p' "$source" >> "$work/sensor-modes.h"
    sed -n -E '/^static int s5k(4e6|2p2)_set_fmt\(/,/^}$/p' "$source" >> "$work/sensor-formats.h"
done
"${HOSTCC:-cc}" -std=gnu11 -O2 -Wall -Wextra -Werror -Wno-unused-parameter \
    -I"$work" "$root/test-sensor-modes.c" -o "$work/test-modes"
"$work/test-modes"
