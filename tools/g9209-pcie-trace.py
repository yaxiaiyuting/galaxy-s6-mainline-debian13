#!/usr/bin/env python3
"""Read SM-G9209 Wi-Fi PCIe sideband registers and retain a bounded transition history."""

import argparse
from collections import deque
from contextlib import ExitStack
import json
import mmap
import os
from pathlib import Path
import struct
import sys
import time


DT = Path("/proc/device-tree")
ROOT = Path("/sys/bus/pci/devices/0000:00:00.0")
EP = Path("/sys/bus/pci/devices/0000:01:00.0")
PLATFORM = Path("/sys/bus/platform/devices/157b0000.pcie")
MODEL = b"Samsung Galaxy S6 (SM-G9209 / zeroflte)"
REGIONS = {b"elbi": (0x15660000, 4096), b"gates": (0x156e0000, 0xd00),
           b"cmu": (0x156e0f00, 4), b"pmu": (0x105c071c, 4)}
# Compare with the Wi-Fi-only masks in pci-exynos7420.c. UFS uses other bits.
GATES = {0x800: 0x01323e00, 0x900: 0xb4400000, 0xa04: 0x11101, 0xa08: 0x1100, 0xa0c: 0x10000000}
ELBI = {"level": 0x004, "special": 0x008, "enLevel": 0x010, "enSpecial": 0x014,
        "start": 0x02c, "exitL1": 0x040, "link": 0x074, "dstate": 0x088, "l1Mode": 0x0f4}


def emit(kind, **fields):
    print(json.dumps({"event": kind, **fields}, separators=(",", ":"), allow_nan=False), flush=True)


def validate_target():
    node = DT / "pcie@157b0000"
    if (DT / "model").read_bytes().rstrip(b"\0") != MODEL or os.uname().machine != "aarch64":
        raise ValueError("expected SM-G9209 arm64")
    names = (node / "reg-names").read_bytes().rstrip(b"\0").split(b"\0")
    regions = dict(zip(names, struct.iter_unpack(">QQ", (node / "reg").read_bytes()), strict=True))
    if ((node / "compatible").read_bytes().split(b"\0")[0] != b"samsung,exynos7420-pcie" or
            any(regions.get(name) != pair for name, pair in REGIONS.items()) or
            not (PLATFORM / "of_node").samefile(node) or not ROOT.resolve().is_relative_to(PLATFORM.resolve()) or
            not EP.resolve().is_relative_to(ROOT.resolve())):
        raise ValueError("unexpected Wi-Fi controller or board resources")
    for path, vendor, device in ((ROOT, 0x144d, 0xa574), (EP, 0x14e4, 0x43e9)):
        if int((path / "vendor").read_text(), 16) != vendor or int((path / "device").read_text(), 16) != device:
            raise ValueError("unexpected cached PCI identity")


def word(page, offset):
    return struct.unpack_from("<I", page, offset)[0]


def pci_id(node):
    # PCI config reads invoke the platform driver's DBI and iATU accessors.
    # Keep these out of the high-frequency, passive sideband sampling loop.
    try:
        with (node / "config").open("rb", buffering=0) as file:
            data = file.read(4)
            return f"{word(data, 0):08x}" if len(data) == 4 else "short"
    except OSError as exc:
        return f"errno-{exc.errno}"


def interrupts():
    rows = Path("/proc/interrupts").read_text().splitlines()
    result = {}
    cpus = len(rows[0].split())
    for line in rows[1:]:
        if "DW-PCI-MSI-0000:01:00.0" in line and "brcmf" in line:
            key = "msi"
        elif "exynos7420-pcie" in line and "237" in line.split()[cpus + 1:]:
            key = "gic"
        else:
            continue
        result[key] = sum(map(int, line.split()[1:cpus + 1]))
    return result


class Probe:
    def __init__(self, stack):
        validate_target()
        with open("/dev/mem", "rb", buffering=0,
                  opener=lambda path, flags: os.open(path, flags | os.O_SYNC)) as mem:
            for name in ("elbi", "gates", "pmu"):
                base = REGIONS[name.encode()][0] & ~4095
                region = mmap.mmap(mem.fileno(), 4096, flags=mmap.MAP_SHARED,
                                   prot=mmap.PROT_READ, offset=base)
                setattr(self, name, stack.enter_context(region))

    def read(self, config):
        row = {"t": round(time.monotonic(), 6), **interrupts()}
        pmu = word(self.pmu, 0x71c)
        gates = {f"{offset:03x}": word(self.gates, offset) for offset in GATES}
        qch = word(self.gates, 0xf00)
        row.update(pmu=pmu, qch=qch, gates=gates, mux=word(self.gates, 0x200))
        if not (PLATFORM / "driver").is_symlink():
            return dict(row, state="unbound")
        if pmu == 0xffffffff or not pmu & 1 or not qch & 1 or any(
                gates[f"{reg:03x}"] & mask != mask for reg, mask in GATES.items()):
            return dict(row, state="clock-or-power")
        row.update({key: word(self.elbi, offset) for key, offset in ELBI.items()})
        row["ltssm"] = row["link"] & 31
        if not row["start"] & 1 or row["ltssm"] not in range(0x0d, 0x16):
            return dict(row, state="link")
        if config:
            row["rp"] = pci_id(ROOT)
            if row["rp"] == "ffffffff":
                return dict(row, state="root-ff")
            if row["rp"] != "a574144d":
                return dict(row, state="read-error")
            row["ep"] = pci_id(EP)
            if row["ep"] == "ffffffff":
                return dict(row, state="endpoint-ff")
            if row["ep"] != "43e914e4":
                return dict(row, state="read-error")
        return dict(row, state="ok" if config else "sideband")


def reason(previous, row, last_state):
    state = row["state"]
    if previous is None:
        return "initial"
    if state != "sideband" and state != last_state:
        if state == "ok":
            return "ids-readable"
        return state
    for key, mask in (("special", 4), ("level", 0x10)):
        if key in previous and row.get(key, 0) & mask and not previous[key] & mask:
            return f"{key}-rise"
    return None


def trace(probe, seconds, period, config_interval):
    history = deque(maxlen=40)
    start = deadline = next_config = time.monotonic()
    previous = last_state = None
    events = post = 0
    samples = overruns = 0
    while True:
        now = time.monotonic()
        config = now >= next_config
        if config:
            next_config = now + config_interval - period * 0.1
        row = probe.read(config)
        samples += 1
        why = reason(previous, row, last_state)
        if why:
            emit("observation", reason=why, previous=last_state, **row)
            if previous is not None:
                events += 1
                for old in history:
                    emit("before", **old)
                history.clear()
                post = 12
        elif post:
            emit("after", **row)
            post -= 1
        if row["state"] != "sideband":
            last_state = row["state"]
        history.append(row)
        previous = row
        deadline += period
        now = time.monotonic()
        if events >= 6 or deadline >= start + seconds:
            break
        if deadline <= now:
            overruns += 1
            deadline = now + period
        time.sleep(max(0, deadline - now))
    emit("end", samples=samples, transitions=events, overruns=overruns,
         duration=round(time.monotonic() - start, 3), last=last_state)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--seconds", type=int, default=0, help="default one snapshot, max 43200")
    parser.add_argument("--interval-ms", type=int, default=250, help="sideband period, 100..2000 ms")
    parser.add_argument("--config-seconds", type=int, default=2, help="PCI config period, 1..60 s")
    args = parser.parse_args()
    if not (0 <= args.seconds <= 43200 and 100 <= args.interval_ms <= 2000 and
            1 <= args.config_seconds <= 60):
        parser.error("invalid capture interval or duration")
    try:
        with ExitStack() as stack:
            probe = Probe(stack)
            emit("start", boot=Path("/proc/sys/kernel/random/boot_id").read_text().strip(),
                 release=os.uname().release, intervalMs=args.interval_ms, configSeconds=args.config_seconds)
            trace(probe, args.seconds, args.interval_ms / 1000, args.config_seconds)
    except (OSError, ValueError, struct.error) as exc:
        sys.exit(f"PCIe trace unavailable: {exc}")


if __name__ == "__main__":
    main()
