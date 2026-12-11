#!/usr/bin/env python3
"""Offline checks for the staged, sensor-only handset helper. No devices are opened."""

import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from unittest import mock

sys.dont_write_bytecode = True
stage = Path(sys.argv[1]).resolve()
spec = importlib.util.spec_from_file_location("sensor", stage / "bin/rear-sensor-check.py")
sensor = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sensor)
version = (stage / "bin/kernel-version").read_text().strip()


def reject(action):
    try:
        action()
    except (RuntimeError, OSError, subprocess.CalledProcessError):
        return
    raise AssertionError("negative test unexpectedly succeeded")


sensor.verify(stage, sensor.RELEASE, version)
reject(lambda: sensor.verify(stage, sensor.RELEASE, version + "-wrong"))
reject(lambda: sensor.verify(stage, "wrong", version))
with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    fw = root / "fw"
    fw.mkdir()
    first, second, third = sensor.FIRMWARE
    shutil.copyfile(stage / sensor.FW_PATH / first, fw / first)
    original = (fw / first).stat().st_ino
    try:
        with sensor.temporary_firmware(stage, fw):
            assert all((fw / name).exists() for name in sensor.FIRMWARE)
            raise InterruptedError("simulated module failure")
    except InterruptedError:
        pass
    assert list(fw.iterdir()) == [fw / first] and (fw / first).stat().st_ino == original
    (fw / second).write_bytes(b"other local firmware")
    reject(lambda: sensor.check_firmware(fw))
    assert not (fw / third).exists()
    (fw / second).unlink()
    (fw / second).symlink_to(root / "missing")
    reject(lambda: sensor.check_firmware(fw))
    (fw / second).unlink()
    with sensor.temporary_firmware(stage, fw):
        (fw / second).unlink()
        (fw / second).write_bytes(b"replacement")
    assert (fw / second).read_bytes() == b"replacement" and not (fw / third).exists()
    shutil.copytree(stage, root / "sample")
    (root / "sample" / sensor.MODULE).write_bytes(b"damaged driver")
    reject(lambda: sensor.verify(root / "sample", sensor.RELEASE, version))

# Exercise rollback if module parameter readback fails. Never execute insmod/rmmod.
with mock.patch.object(sensor.subprocess, "run") as run, \
        mock.patch.object(Path, "read_text", side_effect=OSError("missing parameter")):
    reject(lambda: sensor.run_sensor("module.ko", True))
    assert run.call_args_list == [
        mock.call(["insmod", "module.ko", "sensor_only=1", "test_lens=1"], check=True),
        mock.call(["rmmod", "g9209_rear"], check=True),
    ]
with mock.patch.object(sensor.subprocess, "run", side_effect=OSError("busy")) as run:
    reject(lambda: sensor.run_sensor("module.ko", False))
    run.assert_called_once_with(["insmod", "module.ko", "sensor_only=1"], check=True)

with mock.patch.object(os, "open", return_value=37), mock.patch.object(os, "close") as close, \
        mock.patch.object(sensor.fcntl, "ioctl") as ioctl:
    cap = b"exynos7420-cam".ljust(16, b"\0") + b"Exynos 7420 Front Camera".ljust(88, b"\0")
    ioctl.side_effect = [cap, OSError("front camera in use")]

    def reserve():
        with sensor.reserve_front("/dev/video-test"):
            raise AssertionError("busy camera was not detected")

    reject(reserve)
    close.assert_called_once_with(37)
print("Sensor-only helper: manifest, kernel, reservation, unload and firmware rollback passed")
