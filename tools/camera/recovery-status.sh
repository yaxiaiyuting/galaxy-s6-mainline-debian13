#!/bin/sh
# Read-only. Run on the handset before reloading drivers or resetting it again.
set -eu
export LC_ALL=C
model=$(tr -d '\000' 2>/dev/null </proc/device-tree/model || :)
if [ "$model" != "Samsung Galaxy S6 (SM-G9209 / zeroflte)" ]; then
    echo "Not the SM-G9209 camera target" >&2
    exit 1
fi
printf 'Model %s\n' "$model"
uname -a
cat /proc/sys/kernel/random/boot_id /proc/uptime
pattern='g9209[-_]rear|s5k2p2|73c2|s5k4e6|exynos7420[-_]cam|CSIS[01_ ]|FLITE|CAM0|CAM_PLL|M4S4|sysmmu|SError|asynchronous abort|watchdog|soft lockup|hard LOCKUP|rcu.*stall|panic|Call trace|pc :|lr :|Internal error|blocked for more than|Oops:|Unable to handle kernel|uvlo|under.?voltage|brown.?out|reset reason|ramoops|ufs.*(error|timeout)|brcmf.*(timed out|timeout|trap|hang)'
printf '\nPrevious kernel evidence\n'
if command -v python3 >/dev/null; then
    # Keep this self-contained for "ssh ... sh -s". Linux pstore compresses
    # with raw DEFLATE (-MAX_WBITS), with possible RAM ECC notices appended.
    python3 -I -B - "$pattern" /sys/fs/pstore /var/lib/systemd/pstore <<'PSTORE' || echo "pstore inspection incomplete"
from collections import deque
import hashlib
import os
from pathlib import Path
import re
import stat
import sys
import zlib

pattern = re.compile(sys.argv[1], re.I)
limit = 2 * 1024 * 1024
valid = re.compile(r"(?:console-|dmesg-)[a-zA-Z0-9_.-]+|dmesg[.]txt")
stack = re.compile(r"\b[A-Za-z_][.A-Za-z_0-9]*\+0x[0-9a-f]+/0x[0-9a-f]+", re.I)


def read_record(path):
    fd = os.open(path, os.O_NOFOLLOW | os.O_RDONLY | os.O_NONBLOCK)
    with os.fdopen(fd, "rb") as stream:
        if not stat.S_ISREG(os.fstat(fd).st_mode):
            raise ValueError("not a regular record")
        raw = stream.read(limit + 1)
    if len(raw) > limit:
        raise ValueError("record exceeds 2 MiB")
    print(hashlib.sha256(raw).hexdigest(), ascii(str(path)), len(raw), "bytes")
    if path.name.endswith(".enc.z"):
        decoder = zlib.decompressobj(-zlib.MAX_WBITS)
        raw = decoder.decompress(raw, limit + 1)
        if len(raw) > limit or decoder.unconsumed_tail:
            raise ValueError("inflated record exceeds 2 MiB")
        if not decoder.eof:
            raise ValueError("truncated DEFLATE record")
        if decoder.unused_data and not decoder.unused_data.lstrip().startswith(b"ECC:"):
            raise ValueError("unknown trailer after DEFLATE record")
        print("Inflated", len(raw), "bytes")
    lines = deque(maxlen=120)
    trace = 0
    for line in raw.decode("ascii", "replace").splitlines():
        line = re.sub(r"[^ -~]", " ", line)[:1024]
        if pattern.search(line) or (trace and stack.search(line)):
            lines.append(line)
        trace = 32 if "call trace:" in line.lower() else max(0, trace - 1)
    for line in lines:
        print(line)


for base in map(Path, sys.argv[2:]):
    records = []
    if not base.is_dir() or base.is_symlink():
        continue
    for directory, dirs, files in os.walk(base, followlinks=False):
        if len(Path(directory).relative_to(base).parts) >= 4:
            dirs.clear()
        for name in files:
            if not valid.fullmatch(name):
                continue
            path = Path(directory) / name
            try:
                info = path.lstat()
                if stat.S_ISREG(info.st_mode):
                    records.append((info.st_mtime_ns, path))
            except OSError:
                print("Cannot stat record", ascii(str(path)))
    print("pstore records", base, len(records), "examining newest 48")
    for _, path in sorted(records, reverse=True)[:48]:
        try:
            read_record(path)
        except (OSError, ValueError, zlib.error) as err:
            print("Unreadable pstore record", ascii(str(path)), ascii(str(err)))
PSTORE
else
    for log in /sys/fs/pstore/* /var/lib/systemd/pstore/* /var/lib/systemd/pstore/*/*; do
        [ -r "$log" ] && [ -f "$log" ] && [ ! -L "$log" ] || continue
        case "${log##*/}" in
            console-*|dmesg-*|dmesg.txt) ;;
            *) continue ;;
        esac
        sha256sum "$log"
        case "$log" in
            *.enc.z) printf 'raw DEFLATE requires Python 3, retained %s\n' "$log" ;;
            *) grep -aiE "$pattern" "$log" | tail -90 ;;
        esac
    done
fi
if command -v journalctl >/dev/null; then
    journalctl --list-boots --no-pager 2>/dev/null | tail -7
    journalctl -u systemd-pstore.service -o cat --no-pager -n 100 2>/dev/null |
        grep -aiE "$pattern" | tail -60
    # A later restart may have displaced the failed experiment from boot -1.
    for boot in -1 -2 -3 -4 -5 -6; do
        if [ "$boot" != -1 ] && ! journalctl -k -b "$boot" --no-pager 2>/dev/null |
            grep -iE 'g9209[-_]rear|s5k2p2|73c2' >/dev/null; then
            continue
        fi
        printf 'Kernel boot %s\n' "$boot"
        journalctl -k -b "$boot" -o short-monotonic --no-pager 2>/dev/null |
            grep -iE "$pattern" | tail -90
    done
fi
printf '\nCurrent boot\n'
dmesg | grep -Ei "$pattern" | tail -35
grep -E '^Cma(Total|Free):' /proc/meminfo || :
grep -E '^(exynos7420_cam|g9209_rear|g9209_rear_probe|s5k4e6|v4l2_cci) ' /proc/modules || :
grep -iE 'camera|csis|flite|7420-cam' /proc/interrupts || :
for file in /sys/class/power_supply/*/capacity /sys/class/power_supply/*/status \
            /sys/class/power_supply/*/online /sys/class/power_supply/*/voltage_now \
            /sys/class/power_supply/*/current_now /sys/class/power_supply/*/temp \
            /sys/module/max77843_charger/parameters/safe_bringup \
            /sys/module/max77843_charger/parameters/charge_enable; do
    if [ -r "$file" ]; then
        printf '%s ' "$file"
        cat "$file" || printf 'unavailable\n'
    fi
done
if [ -b /dev/disk/by-partlabel/BOOT ]; then
    sha256sum /dev/disk/by-partlabel/BOOT
fi
for node in /sys/class/video4linux/*; do
    [ -r "$node/name" ] || continue
    printf '%s  ' "${node##*/}"
    cat "$node/name"
    for attr in g9209_side g9209_frame_counts g9209_last_stop_status; do
        if [ -r "$node/$attr" ]; then
            printf '%s ' "$attr"
            cat "$node/$attr"
        fi
    done
done
for file in /lib/firmware/samsung/g9209-73c2-probe.bin \
            /lib/firmware/samsung/companion_fw_2p2_evt1.bin \
            /lib/firmware/samsung/s5k2p2-f0-*.bin \
            /lib/firmware/samsung/s5k4e6-evt1-*.bin; do
    if [ -f "$file" ]; then
        sha256sum "$file"
    fi
done
for lamp in /sys/class/backlight/*/actual_brightness; do
    if [ -r "$lamp" ]; then
        printf 'Backlight '
        cat "$lamp"
    fi
done
