#!/usr/bin/env python3
"""Exercise cam output parsing and anonymous PPM handoff without camera access."""

import hashlib
import json
import math
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
from unittest import mock

sys.dont_write_bytecode = True
import capture_check as check


def reject(function, *args):
    try:
        function(*args)
    except ValueError:
        return
    raise AssertionError("invalid capture passed")


def outputs(side, mode, request=None, frames=3):
    request = request or {}
    model, location, rotation = check.MODELS[side]
    width, height = check.SIZES[side][mode]
    ccm = ([1.3, -0.2, -0.1, -0.2, 1.4, -0.2, 0, -0.4, 1.4] if side == "rear"
           else [1, 0, 0, 0, 1, 0, 0, 0, 1])
    controls = ["AwbEnable", "AeEnable", "ExposureValue", "ColourGains", "AeFlickerMode",
                "AeFlickerPeriod", "ExposureTime", "AnalogueGain"]
    if side == "rear":
        controls += ["AfMode", "AfTrigger", "AfState", "FocusFoM"]
    camera = "platform/i2c-5/5-002d s5k2p2" if side == "rear" else "/base/i2c-camera-front/camera@35"
    using = f"Using camera {camera} as cam0\n"
    info = (using + f"Property: Location = {location}\nProperty: Rotation = {rotation}\n"
            f"Property: Model = {model}\n0: {width}x{height}-BGR888\n")
    info += "".join(f"Control: [in   ] libcamera::{name}: [0..1]\n" for name in controls)
    log = using
    hts, vts, mhz = check.TIMING[side, mode]
    interval = round(vts * hts / mhz)
    for i in range(frames):
        sequence = i * (3 if side == "rear" and mode == "full" else 1)
        timestamp = 286588222000 + interval * sequence * 1000
        metadata = {"SensorTimestamp": timestamp, "AwbEnable": True, "AeEnable": True,
                    "ExposureValue": 0.0, "SensorBlackLevels": [4096] * 4,
                    "ColourGains": [1.0, 1.0], "ColourCorrectionMatrix": ccm}
        if side == "rear":
            metadata.update(AfMode=2, AfState=1, FocusFoM=4100 + i)
        metadata.update(AeFlickerPeriod=0, AeFlickerMode=0, FrameDuration=interval)
        metadata.update(request)
        if request.get("AfMode") == 1:
            metadata.pop("AfTrigger", None)
            metadata["AfState"] = 1 if i < 76 else 2
        us = request.get("ExposureTime", request.get("AeFlickerPeriod", 256 * hts / mhz))
        lines = math.floor(us * mhz / hts + 0.5) if i >= 3 else 256
        metadata["ExposureTime"] = math.floor(lines * hts / mhz + 0.5)
        metadata["AnalogueGain"] = math.floor(request.get("AnalogueGain", 1) * 32 + 0.5) / 32 if i >= 3 else 1
        log += (f"{timestamp / 1e9:.6f} (30.00 fps) cam0-stream0 seq: {sequence:06d} "
                f"bytesused: {((width * 3 + 7) & ~7) * height}\n")
        log += "".join(f"\t{k} = {json.dumps(v)}\n" for k, v in metadata.items())
    return camera, info, log


for side in check.MODELS:
    for mode, size in check.SIZES[side].items():
        camera, info, log = outputs(side, mode)
        assert check.profile(info, side, size) == camera
        report = check.stream_report(log, side, size, 3)
        hts, vts, mhz = check.TIMING[side, mode]
        stride = 3 if (side, mode) == ("rear", "full") else 1
        interval = round(hts * vts / mhz)
        assert report["fps"] == round(1e6 / interval / stride, 2) and report["gaps"] == 2 * (stride - 1)
        assert report["medianSensorIntervalUs"] == interval
        assert report["samples"][2]["lines"] == 256 and report["samples"][1]["gainCode"] == 32
        if side == "rear":
            assert report["samples"][2]["focusFoM"] == 4102
            reject(check.stream_report, log.replace("4102", "-1"), side, size, 3)
        for key in ("Rotation", "AeEnable", "ColourGains", "BGR888", "Model"):
            reject(check.profile, info.replace(key, "missing"), side, size)
        for old, new in (("bytesused: ", "bytesused: 1"), ("AwbEnable", "Missing"),
                         ("4096", "4288"), ("Timestamp", "Other"), ("[1.0, 1.0]", "[NaN, 1.0]"),
                         ("seq: 000000", "seq: 123456"), ("ColourCorrectionMatrix", "Missing"),
                         ("ExposureTime", "Missing"), ("AnalogueGain = 1", "AnalogueGain = 1.013"),
                         ("FrameDuration", "Other"), ("AeFlickerMode = 0", "AeFlickerMode = 1")):
            reject(check.stream_report, log.replace(old, new, 1), side, size, 3)
        reject(check.stream_report, log, side, size, 4)
        manual = check.settings(side, mode, 8, None, 10000, 2.02, [1.6, 2.0])
        script = check.capture_script(manual)
        assert "  - 0:" in script and "AeEnable: false" in script and "ColourGains: [1.6, 2.0]" in script
        _, _, log = outputs(side, mode, manual, 8)
        report = check.stream_report(log, side, size, 8, manual)
        assert report["samples"][0]["gainCode"] == 32 and report["samples"][-1]["gainCode"] == 65
        reject(check.stream_report, log.replace("2.03125", "2.0"), side, size, 8, manual)
        reject(check.stream_report, log.replace("[1.6, 2.0]", "[1.0, 2.0]"), side, size, 8, manual)
        for mains in (50, 60):
            auto = check.settings(side, mode, 10, mains, ev=-0.5)
            _, _, log = outputs(side, mode, auto, 10)
            flicker = check.stream_report(log, side, size, 10, auto)["flicker"]
            assert flicker["aligned"] == 7 and flicker["eligible"] == 7
            reject(check.stream_report, log, side, size, 10, manual)
        for args in [(50, 10000, 1), (None, 40000, 1), (None, 10000, float("nan")),
                     (None, 10000), (None, None, None, [2, 12]), (60, None, None, None, 3)]:
            reject(check.settings, side, mode, 10, *args)
        reject(check.settings, side, mode, 2, None, 10000, 1)
        reject(check.settings, side, mode, 0, 50)

# A 1920x1080 front viewfinder still needs the long exposure of the full sensor mode.
long_shutter = check.settings("front", "1080p", 10, exposure_us=32964, gain=1)
_, _, log = outputs("front", "1080p", long_shutter, 10)
desktop = ("front", (1920, 1080), 10, long_shutter)
assert check.stream_report(log, *desktop)["samples"][-1]["lines"] == 2032
reject(check.stream_report, log.replace("ExposureTime = 32964", "ExposureTime = 17066"), *desktop)
reject(check.settings, "front", "1080p", 10, None, 32965, 1)
reject(check.settings, "rear", "1080p", 10)
print("Front 1080p: 2032-line shutter verified, stale 1052-line limit rejected")

_, _, log = outputs("front", "preview")
ccm = [1.3, -0.2, -0.1, -0.15, 1.2, -0.05, 0.0, -0.3, 1.3]
q10 = [round(v * 1024) / 1024 for v in ccm]
custom = log.replace(json.dumps(check.IDENTITY), json.dumps(q10)).replace("[4096, 4096, 4096, 4096]",
                                                                       "[4288, 4288, 4288, 4288]")
front = ("front", (1300, 980), 3, {})
assert check.stream_report(custom, *front, ccm, 67)["last"]["ColourCorrectionMatrix"] == q10
reject(check.stream_report, custom, *front, None, 67)
reject(check.stream_report, custom, *front, ccm, 64)
reject(check.stream_report, log, *front, ccm)
print("Front colour: staged Q10 transform and measured pedestal checked independently")

# Only one trigger, with the same preview exposure as the separate OIS measurement.
for side, mode, count in (("front", "preview", 120), ("rear", "full", 110),
                          ("rear", "preview", 109), ("rear", "preview", 121)):
    reject(check.settings, side, mode, count, None, None, None, None, None, True)
trigger = check.settings("rear", "preview", 110, exposure_us=2688, gain=1, af_once=True)
script = check.capture_script(trigger)
assert script.count("AfTrigger: 0") == 1 and "AfMode: 1" in script and "loop" not in script
camera, info, log = outputs("rear", "preview", trigger, 110)
af_args = ("rear", check.SIZES["rear"]["preview"], 110, trigger)
af = check.stream_report(log, *af_args)["singleAF"]
assert af == {"firstFocusedSeq": 76, "scanningFrames": 76, "focusedFrames": 34,
              "peakFoM": 4209, "finalMedianFoM": 4208}
for old, new, n in (("AfMode = 1", "AfMode = 2", 1), ("AfState = 1", "AfState = 2", 1),
                    ("AfState = 1", "AfState = 3", 1), ("AfState = 2", "AfState = 1", 32),
                    ("AfState = 2", "AfState = 1", 34), ("FocusFoM = 4209", "FocusFoM = 0", 1)):
    reject(check.stream_report, log.replace(old, new, n), *af_args)
reject(check.stream_report, log.replace("AfState = 2\n\tFocusFoM = 4180",
                                        "AfState = 1\n\tFocusFoM = 4180"), *af_args)
with mock.patch.object(check, "target"), mock.patch.object(check, "counters") as stats, \
        mock.patch.object(check, "read_ppm", return_value={}), mock.patch.object(check.subprocess, "run") as run, \
        mock.patch.object(check, "cached_focus", return_value=336) as focus:
    args = (Path("/unused"), "rear", "preview", "2", 110, trigger)
    for final in ((0, 110, 2), (0, 120, 1)):
        stats.side_effect = [(0, 0, 0), (0, 110, 2), final]
        run.side_effect = [subprocess.CompletedProcess([], 0, stdout, "") for stdout in (info, log)]
        if final[1] == 110:
            assert check.check(*args)["singleAF"]["cachedFocusCode"] == 336
        else:
            reject(check.check, *args)
    assert focus.call_count == 2

# Model one V4L2 character device. Never issue real ioctls, even on the host.
with tempfile.TemporaryDirectory() as name, mock.patch.object(check.fcntl, "ioctl") as ioctl:
    root = Path(name)
    subdev = root / "v4l-subdev2"
    subdev.mkdir()
    (subdev / "name").write_text("s5k4e6 2-0035\n")
    reject(check.cached_focus, root, root)
    (subdev / "name").write_text("s5k2p2 3-002d\n")
    (subdev / "dev").write_text("81:2\n")
    dev = root / "dev"
    dev.mkdir()
    (dev / subdev.name).touch()
    reject(check.cached_focus, root, dev)
    with mock.patch.object(check.os, "fstat") as fstat:
        fstat.return_value = mock.Mock(st_mode=0o020600, st_rdev=os.makedev(81, 7))
        reject(check.cached_focus, root, dev)
        ioctl.assert_not_called()
        fstat.return_value.st_rdev = os.makedev(81, 2)
        for code in (0, 272, 511, -1, 512):
            ioctl.return_value = struct.pack("=Ii", 0x009a090a, code)
            if 0 <= code <= 511:
                assert check.cached_focus(root, dev) == code
            else:
                reject(check.cached_focus, root, dev)
            assert ioctl.call_args.args[1:] == (0xc008561b, struct.pack("=Ii", 0x009a090a, -1))
        ioctl.return_value = struct.pack("=Ii", 0x009a090b, 0)
        reject(check.cached_focus, root, dev)
    second = root / "v4l-subdev3"
    second.mkdir()
    (second / "name").write_text("s5k2p2 4-002d\n")
    reject(check.cached_focus, root, dev)
print("Single AF: one trigger, stable focus, cached 9-bit command, subdevice identity and idle checks passed")

# Test the actual descriptor inheritance and truncating writer on a private file.
with check.memory_ppm() as (path, fd):
    program = """
import sys
with open(sys.argv[1], 'wb') as ppm:
    ppm.write(b'P6\\n128 128\\n255\\n' + bytes((64, 118, int(sys.argv[2]))) * 128 * 128)
"""
    for b in (125, 203):
        subprocess.run([sys.executable, "-c", program, path, str(b)], check=True, pass_fds=(fd,))
        assert check.read_ppm(fd, (128, 128))["p50"] == [64, 118, b]
    out = path.parent / "chart.ppm"
    digest = check.export_chart(fd, out)
    assert out.stat().st_mode & 0o777 == 0o600
    assert digest == hashlib.sha256(out.read_bytes()).hexdigest()
    assert out.read_bytes() == os.pread(fd, os.fstat(fd).st_size, 0)
    try:
        check.export_chart(fd, out)
    except FileExistsError:
        pass
    else:
        raise AssertionError("chart overwrite allowed")
    assert not list(path.parent.glob(".g9209-chart-*"))
    with mock.patch.object(check, "target") as gate:
        options = (Path("/unused"), "front", "preview", "1", 12)
        manual = check.settings("front", "preview", 12, exposure_us=5000, gain=1, wb=[1.25, 1.5])
        reject(check.check, *options, manual, None, 64, out)
        reject(check.check, *options, {}, None, 64, path.parent / "new.ppm")
        reject(check.check, *options, manual, None, 64, path.parent / "new.jpg")
        reject(check.check, Path("/unused"), "rear", "preview", "1", 12, manual,
               None, 64, path.parent / "new.ppm")
        gate.assert_not_called()
    print("Explicit chart export: locked controls, SHA256, private mode and no overwrite passed")
    os.ftruncate(fd, 64)
    reject(check.read_ppm, fd, (128, 128))
assert not path.parent.exists()

# A wrong side, stale driver gate or preflight-only call must never launch capture.
camera, info, log = outputs("rear", "preview")
with mock.patch.object(check, "target") as gate, mock.patch.object(check.subprocess, "run") as run:
    run.return_value = subprocess.CompletedProcess([], 0, info, "")
    args = (Path("/unused"), "rear", "preview", "2")
    assert check.check(*args, 0)["frames"] == 0
    reject(check.check, Path("/unused"), "front", "preview", "2", 3)
    gate.side_effect = [None, ValueError("disabled")]
    reject(check.check, *args, 3)
    assert run.call_count == 3
    assert not any("--capture=" in str(call) for call in run.call_args_list)
with mock.patch.object(check, "target"), mock.patch.object(check, "counters") as stats, \
        mock.patch.object(check, "read_ppm", return_value={}), mock.patch.object(check.subprocess, "run") as run:
    args = (Path("/unused"), "rear", "preview", "2", 3)
    for fail in (True, False):
        run.side_effect = [subprocess.CompletedProcess([], 0, stdout, "") for stdout in (info, log)]
        stats.side_effect = [(0, 0, 0), ValueError("timeout") if fail else (0, 5, 2)]
        if fail:
            reject(check.check, *args)
        else:
            report = check.check(*args)
            assert (report["receiverFrames"], report["discardFrames"], report["shutdownStatus"]) == (5, 2, 0)
        assert stats.call_args == mock.call("rear", running=False, minimum=3)
print("Capture checker: both cameras and modes, shutter, gain, WB, 50/60 Hz, stale metadata, stream gaps, identity, gate and memfd passed")
