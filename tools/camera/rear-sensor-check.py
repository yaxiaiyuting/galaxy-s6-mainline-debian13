#!/usr/bin/env python3
"""Check the SM-G9209 rear sensor without binding a receiver or starting DMA."""

import argparse
from contextlib import contextmanager, ExitStack
import fcntl
import hashlib
import os
from pathlib import Path
import re
import signal
import struct
import subprocess
import tempfile

MODEL = "Samsung Galaxy S6 (SM-G9209 / zeroflte)"
RELEASE = "7.4.0-rc5-dirty-camera"
MODULE = Path("modules") / RELEASE / "g9209-rear.ko"
FIRMWARE = {
    "companion_fw_2p2_evt1.bin": "80196df3922dc337f25407bdfc4aa1688f410e404b20afb2e8255079e2e7726f",
    "s5k2p2-f0-2664x1500.bin": "92af1fe137e39536c96a895ceb28d7208de88d1888112443ba2756ab042e790a",
    "s5k2p2-f0-5328x3000.bin": "36339005c735e666885cea1b03ea5cf5b8f6a9e5c48787d0097cee5127893cc0",
}
FW_PATH = Path("lib/firmware/samsung")
# Linux arm64 UAPI, struct v4l2_capability (104) and v4l2_requestbuffers (20).
VIDIOC_QUERYCAP, VIDIOC_REQBUFS = 0x80685600, 0xC0145608


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def verify(stage, release, version):
    # The caller verifies the archive against the independent host digest before extracting.
    require(release == RELEASE, "wrong kernel release")
    entries = {}
    for line in (stage / "SHA256SUMS").read_text().splitlines():
        sha, name = line.split("  ", 1)
        require(re.fullmatch("[0-9a-f]{64}", sha) and name not in entries,
                "bad or duplicate manifest entry")
        entries[name] = sha
    files = [MODULE, Path("bin/kernel-version"), Path("bin/rear-sensor-check.py")]
    files += [FW_PATH / name for name in FIRMWARE]
    for name in files:
        path = stage / name
        require(path.is_file() and not path.is_symlink() and
                digest(path) == entries.get(str(name)), f"package mismatch: {name}")
        if name.name in FIRMWARE:
            require(entries[str(name)] == FIRMWARE[name.name], f"wrong stock firmware: {name}")
    require((stage / "bin/kernel-version").read_text().strip() == version,
            "uname -v differs from the module build, check the current kernel first")


def check_firmware(directory):
    require(directory.is_dir(), f"missing firmware directory: {directory}")
    for name, expected in FIRMWARE.items():
        target = directory / name
        require(not target.is_symlink(), f"refusing firmware symlink: {target}")
        if target.exists():
            require(target.is_file() and digest(target) == expected,
                    f"existing firmware differs, leaving untouched: {target}")


@contextmanager
def temporary_firmware(stage, directory):
    check_firmware(directory)
    with tempfile.TemporaryDirectory(prefix=".camera-", dir=directory) as work:
        created = []
        try:
            for name, expected in FIRMWARE.items():
                target = directory / name
                if target.exists():
                    continue
                source = Path(work) / name
                source.write_bytes((stage / FW_PATH / name).read_bytes())
                require(digest(source) == expected, f"unexpected firmware bytes: {name}")
                source.chmod(0o644)
                # link() fails if another process created the name, without replacing it.
                os.link(source, target)
                created.append((source, target))
            check_firmware(directory)
            yield
        finally:
            for source, target in reversed(created):
                if target.is_file() and not target.is_symlink() and source.samefile(target):
                    if digest(target) == FIRMWARE[target.name]:
                        target.unlink()
                    else:
                        print(f"Preserved modified firmware {target}")


def check_target():
    model = Path("/proc/device-tree/model").read_bytes().rstrip(b"\0").decode()
    require(model == MODEL and os.uname().machine == "aarch64", "wrong camera target")
    require(os.geteuid() == 0, "run on the phone as root")
    for name in ("g9209_rear", "g9209_rear_probe"):
        require(not (Path("/sys/module") / name).exists(), f"{name} is already loaded")
    for name in ("s5k4e6", "exynos7420_cam", "v4l2_cci"):
        require((Path("/sys/module") / name).is_dir(), f"baseline module missing: {name}")


def front_device():
    nodes = []
    for node in Path("/sys/class/video4linux").glob("video[0-9]*"):
        if (node / "name").read_text().strip() == "exynos7420-cam":
            nodes.append(Path("/dev") / node.name)
    require(len(nodes) == 1, "expected the front camera alone")
    return nodes[0]


@contextmanager
def reserve_front(node):
    # Holding the VB2 allocation prevents a concurrent STREAMON, including from PipeWire.
    fd = os.open(node, os.O_RDWR | os.O_NONBLOCK | os.O_CLOEXEC | os.O_NOFOLLOW)
    try:
        cap = fcntl.ioctl(fd, VIDIOC_QUERYCAP, bytes(104))
        require(cap[:16].split(b"\0")[0] == b"exynos7420-cam" and
                cap[16:48].split(b"\0")[0] == b"Exynos 7420 Front Camera", "not the front node")
        request = struct.pack("=5I", 2, 1, 1, 0, 0)
        result = fcntl.ioctl(fd, VIDIOC_REQBUFS, request)
        require(struct.unpack_from("=I", result)[0] >= 2, "front allocation failed")
        yield
    finally:
        os.close(fd)


def run_sensor(module, lens):
    command = ["insmod", str(module), "sensor_only=1"]
    if lens:
        command.append("test_lens=1")
    subprocess.run(command, check=True)
    try:
        parameters = Path("/sys/module/g9209_rear/parameters")
        require((parameters / "sensor_only").read_text().strip() == "Y", "wrong probe mode")
        require((parameters / "test_lens").read_text().strip() == ("Y" if lens else "N"),
                "wrong lens mode")
    finally:
        subprocess.run(["rmmod", "g9209_rear"], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("step", choices=["preflight", "sensor", "lens"], nargs="?",
                        default="preflight", help="default is read-only, lens is a separate run")
    args = parser.parse_args()
    stage = Path(__file__).resolve().parents[1]
    try:
        check_target()
        verify(stage, os.uname().release, os.uname().version)
        firmware = Path("/") / FW_PATH
        check_firmware(firmware)
        node = front_device()
        module = stage / MODULE
        vermagic = subprocess.check_output(["modinfo", "-F", "vermagic", module], text=True)
        require(vermagic.split()[0] == RELEASE and "aarch64" in vermagic.split(),
                "wrong module architecture or release")
        print(f"Preflight passed for {MODEL}, {os.uname().version}, front {node}", flush=True)
        if args.step == "preflight":
            return
        # Defer terminal disconnects until the synchronous check and rollback finish.
        oldmask = signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGHUP, signal.SIGINT, signal.SIGTERM})
        try:
            with ExitStack() as stack:
                lock = stack.enter_context(open("/run/g9209-camera-boot.lock", "a"))
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                check_target()
                stack.enter_context(reserve_front(node))
                stack.enter_context(temporary_firmware(stage, firmware))
                run_sensor(module, args.step == "lens")
        finally:
            signal.pthread_sigmask(signal.SIG_SETMASK, oldmask)
        print(f"{args.step} probe passed and unloaded. Review the new kernel messages.")
    except (OSError, RuntimeError, ValueError, subprocess.CalledProcessError) as err:
        parser.exit(1, f"Rear check stopped: {err}\n")


if __name__ == "__main__":
    main()
