#!/usr/bin/env python3
"""Check the staged SM-G9209 cam and SoftISP. No streaming unless --frames is set."""

import argparse
from contextlib import contextmanager
import fcntl
import hashlib
import json
import math
import os
from pathlib import Path
import re
import stat
import statistics
import struct
import subprocess
import tempfile

from receiver_status import counters


MODELS = {"front": ("s5k4e6", "0", "90"), "rear": ("s5k2p2", "1", "270")}
SIZES = {"front": {"preview": (1300, 980), "1080p": (1920, 1080), "full": (2604, 1960)},
         "rear": {"preview": (1920, 1080), "full": (5324, 3000)}}
# HTS, VTS and pixel rate in MHz. Use the active sensor mode, not the RGB crop.
TIMING = {("front", "preview"): (5650, 1060, 180), ("front", "full"): (2920, 2040, 180),
          ("front", "1080p"): (2920, 2040, 180),
          ("rear", "preview"): (5880, 3172, 560), ("rear", "full"): (5880, 3168, 560)}
MAINS = {50: 10000, 60: 8333}
VIDIOC_G_CTRL = 0xc008561b
V4L2_CID_FOCUS_ABSOLUTE = 0x009a090a
IDENTITY = [1, 0, 0, 0, 1, 0, 0, 0, 1]
MODEL = "Samsung Galaxy S6 (SM-G9209 / zeroflte)"
FRAME = re.compile(r"(\d+)\.(\d{6}) \([0-9.]+ fps\) cam0-stream0 seq: (\d+) bytesused: (\d+)")


def require(condition, message):
    if not condition:
        raise ValueError(message)


def target(side, capture):
    require(os.uname().machine == "aarch64" and
            Path("/proc/device-tree/model").read_bytes().rstrip(b"\0").decode() == MODEL,
            "wrong camera target")
    if side == "rear" and capture:
        # Never load a driver or change a parameter to make a check pass.
        params = Path("/sys/module/exynos7420_cam/parameters")
        require((params / "rear_check").read_text().strip() == "0" and
                (params / "rear_dma").read_text().strip() == "Y",
                "rear capture disabled, review the staged receiver checks first")


def profile(text, side, size):
    ids = re.findall(r"^Using camera (.+) as cam0$", text, re.M)
    require(len(ids) == 1 and not ids[0].isdecimal(), "missing stable camera ID")
    props = dict(re.findall(r"^Property: (\w+) = (.+)$", text, re.M))
    require(tuple(props.get(key) for key in ("Model", "Location", "Rotation")) == MODELS[side],
            f"unexpected model, location or mount rotation for {side}")
    controls = set(re.findall(r"^Control: .*?::(\w+):", text, re.M))
    expected = {"AeEnable", "AwbEnable", "ColourGains", "ExposureValue", "ExposureTime",
                "AnalogueGain", "AeFlickerMode", "AeFlickerPeriod"}
    if side == "rear":
        expected.update(("AfMode", "AfTrigger", "AfState", "FocusFoM"))
    require(expected <= controls, f"missing controls {sorted(expected - controls)}")
    require(f"0: {size[0]}x{size[1]}-BGR888" in text.splitlines(), "adjusted output format")
    return ids[0]


def settings(side, mode, frames, mains=None, exposure_us=None, gain=None, wb=None, ev=None, af_once=False):
    require(mode in SIZES[side], "rear preview already uses 1080p, select rear preview")
    hts, vts, mhz = TIMING[side, mode]
    controls = {}
    if af_once:
        require((side, mode) == ("rear", "preview") and 110 <= frames <= 120,
                "single AF requires rear preview with 110 to 120 frames")
        # AfModeAuto / AfTriggerStart only on request zero. cam must not loop the script.
        controls.update(AfMode=1, AfTrigger=0)
    if mains is not None:
        require(mains in MAINS, "expected 50 or 60 Hz")
        controls.update(AeFlickerMode=1, AeFlickerPeriod=MAINS[mains])
    if exposure_us is not None or gain is not None:
        require(mains is None and ev is None, "fixed exposure conflicts with automatic metering")
        require(exposure_us is not None and gain is not None and frames >= 8,
                "provide both exposure and gain with at least 8 frames")
        require(round(4 * hts / mhz) <= exposure_us <= round((vts - 8) * hts / mhz),
                "shutter outside sensor mode limits")
        require(1 <= gain <= 16, "gain outside 1..16")
        controls.update(AeEnable=False, ExposureTime=exposure_us, AnalogueGain=gain)
    if wb is not None:
        require(len(wb) == 2 and all(0.5 <= v <= 4 for v in wb), "invalid manual colour gains")
        controls.update(AwbEnable=False, ColourGains=wb)
    if ev is not None:
        require(-2 <= ev <= 2, "EV outside -2..2")
        controls.update(ExposureValue=ev)
    require(not controls or frames >= 2, "controls require an explicit frame count")
    return controls


def capture_script(controls):
    # cam expects a YAML sequence. JSON arrays and booleans are valid YAML scalars/flow values.
    return "frames:\n  - 0:\n" + "".join(
        f"      {key}: {json.dumps(value, allow_nan=False)}\n" for key, value in controls.items())


def validate_metadata(meta, side, mode, us, controls, expected_ccm=None, black=64):
    require(meta.get("SensorTimestamp", 0) // 1000 == us and us > 0, "timestamp mismatch")
    require(meta.get("AwbEnable") is controls.get("AwbEnable", True) and
            meta.get("AeEnable") is controls.get("AeEnable", True) and
            abs(meta.get("ExposureValue", 10) - controls.get("ExposureValue", 0)) < 0.0001,
            "unexpected exposure or white balance settings")
    for name in ("AeFlickerPeriod", "AeFlickerMode"):
        require(meta.get(name) == controls.get(name, 0), f"unexpected {name}")
    hts, vts, mhz = TIMING[side, mode]
    require(meta.get("FrameDuration") == round(vts * hts / mhz), "wrong sensor frame duration")
    shutter = meta.get("ExposureTime", 0)
    gain = meta.get("AnalogueGain", 0)
    require(type(shutter) is int and 0 < shutter < meta["FrameDuration"], "missing or invalid shutter")
    lines = round(shutter * mhz / hts)
    require(4 <= lines <= vts - 8 and abs(shutter - lines * hts / mhz) <= 0.500001,
            "shutter is not a valid line count")
    require(type(gain) in (float, int) and 1 <= gain <= 16 and abs(gain * 32 - round(gain * 32)) < 0.001,
            "invalid gain code")
    require(meta.get("SensorBlackLevels") == [black * 64] * 4, "unexpected black levels")
    gains = meta.get("ColourGains", [])
    require(len(gains) == 2 and all(0.5 <= x <= 4 for x in gains), "invalid colour gains")
    if "ColourGains" in controls:
        require(all(abs(g - x) < 0.0001 for g, x in zip(gains, controls["ColourGains"])),
                "wrong manual white balance")
    ccm = meta.get("ColourCorrectionMatrix", [])
    require(len(ccm) == 9 and all(math.isfinite(x) for x in ccm), "invalid colour matrix")
    for i in range(0, 9, 3):
        require(abs(sum(ccm[i:i + 3]) - 1) < 0.004, "non-neutral colour matrix")
        if side == "rear":
            require(ccm[i + i // 3] > 1.1, "wrong rear sensor matrix")
    if side == "front":
        if expected_ccm is None:
            require(ccm == IDENTITY, "unexpected front matrix")
        else:
            # Q10 coefficients include WB in the ISP, metadata removes it.
            scale = [gains[0], 1, gains[1]]
            require(all(abs(actual - wanted) <= 0.5 / (1024 * scale[i % 3]) + 0.00001
                        for i, (actual, wanted) in enumerate(zip(ccm, expected_ccm, strict=True))),
                    "front matrix differs from the expected calibration")
        require(not {"AfMode", "AfState", "FocusFoM"}.intersection(meta), "unexpected front AF")
    else:
        require(meta.get("AfMode") == controls.get("AfMode", 2) and meta.get("AfState") in (1, 2, 3),
                "missing or unexpected rear AF status")
        require(type(meta.get("FocusFoM")) is int and 0 <= meta["FocusFoM"] < 2**31,
                "missing rear focus score")


def focus_report(samples):
    """Validate a single scan, including the frames after the algorithm stops moving."""
    states = [s["afState"] for s in samples]
    scores = [s["focusFoM"] for s in samples]
    require(states[0] == 1, "single AF did not start scanning")
    require(3 not in states, "single AF failed, check target texture, lighting and actuator logs")
    require(2 in states, "single AF did not finish in the capture window")
    first = states.index(2)
    require(len(states) - first >= 3 and all(state == 2 for state in states[first:]),
            "single AF did not remain focused for three frames")
    require(min(scores[-3:]) > 0, "no measurable contrast after single AF")
    return {"firstFocusedSeq": samples[first]["seq"], "scanningFrames": first,
            "focusedFrames": len(states) - first, "peakFoM": max(scores),
            "finalMedianFoM": statistics.median(scores[-3:])}


def cached_focus(root=Path("/sys/class/video4linux"), dev=Path("/dev")):
    # Read the driver's last command after clean shutdown. The actuator may
    # already be parked. This is neither a live register nor optical feedback.
    nodes = [p.parent for p in root.glob("v4l-subdev*/name")
             if re.fullmatch(r"s5k2p2 [0-9]+-002d", p.read_text().strip())]
    require(len(nodes) == 1, "cannot identify a unique S5K2P2 subdevice")
    node = nodes[0]
    expected = (node / "dev").read_text().strip()
    fd = os.open(dev / node.name, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW)
    try:
        info = os.fstat(fd)
        require(stat.S_ISCHR(info.st_mode) and
                f"{os.major(info.st_rdev)}:{os.minor(info.st_rdev)}" == expected,
                "rear subdevice identity changed")
        request = struct.pack("=Ii", V4L2_CID_FOCUS_ABSOLUTE, -1)
        ctrl, code = struct.unpack("=Ii", fcntl.ioctl(fd, VIDIOC_G_CTRL, request))
        require(ctrl == V4L2_CID_FOCUS_ABSOLUTE and 0 <= code <= 511, "invalid cached focus command")
        return code
    finally:
        os.close(fd)


def stream_report(text, side, size, count, controls=None, expected_ccm=None, black=64):
    controls = controls or {}
    mode = next(k for k, v in SIZES[side].items() if v == size)
    used = ((size[0] * 3 + 7) & ~7) * size[1]
    frames = []
    for line in text.splitlines():
        match = FRAME.fullmatch(line)
        if match:
            seconds, microseconds, seq, length = map(int, match.groups())
            us = seconds * 1_000_000 + microseconds
            require(length == used, "incomplete RGB buffer")
            require(not frames or (seq > frames[-1][0] and us > frames[-1][1]),
                    "repeated or out-of-order frame")
            frames.append((seq, us, {}))
        elif frames and line.startswith("\t") and " = " in line:
            key, value = line.strip().split(" = ", 1)
            if key in {"SensorTimestamp", "AwbEnable", "AeEnable", "ExposureValue",
                       "ExposureTime", "AnalogueGain", "FrameDuration", "AeFlickerMode", "AeFlickerPeriod",
                       "ColourGains", "SensorBlackLevels", "ColourCorrectionMatrix", "AfMode", "AfState", "FocusFoM"}:
                require(key not in frames[-1][2], "duplicate frame metadata")
                frames[-1][2][key] = json.loads(value)
    require(len(frames) == count and count >= 2, "incomplete stream")
    for _, us, metadata in frames:
        validate_metadata(metadata, side, mode, us, controls, expected_ccm, black)
    hts, _, mhz = TIMING[side, mode]
    line = hts / mhz
    if "ExposureTime" in controls:
        expected_lines = math.floor(controls["ExposureTime"] / line + 0.5)
        expected_gain = math.floor(controls["AnalogueGain"] * 32 + 0.5)
        for _, _, m in frames[-3:]:
            require(round(m["ExposureTime"] / line) == expected_lines and
                    round(m["AnalogueGain"] * 32) == expected_gain, "fixed exposure did not settle")
    elapsed = frames[-1][1] - frames[0][1]
    intervals = [(b[1] - a[1]) / (b[0] - a[0]) for a, b in zip(frames, frames[1:])]
    summary = {"frames": count, "fps": round((count - 1) * 1e6 / elapsed, 2),
               "gaps": frames[-1][0] - frames[0][0] + 1 - count,
               "medianSensorIntervalUs": round(statistics.median(intervals), 1),
               "firstGains": frames[0][2]["ColourGains"], "last": frames[-1][2],
               "exposureSource": "estimated from accepted controls and sensor SOF",
               "samples": [{"seq": seq, "relativeUs": t - frames[0][1],
                            "lines": round(m["ExposureTime"] / line),
                            "gainCode": round(m["AnalogueGain"] * 32),
                            "colourGains": m["ColourGains"]} for seq, t, m in frames]}
    if side == "rear":
        for sample, (_, _, meta) in zip(summary["samples"], frames):
            sample.update(afState=meta["AfState"], focusFoM=meta["FocusFoM"])
        if controls.get("AfMode") == 1:
            summary["singleAF"] = focus_report(summary["samples"])
    if period := controls.get("AeFlickerPeriod"):
        eligible = [m["ExposureTime"] for _, _, m in frames if m["ExposureTime"] >= period - line / 2 - 1]
        summary["flicker"] = {"periodUs": period, "eligible": len(eligible),
                              "aligned": sum(abs(t - round(t / period) * period) <= line / 2 + 1
                                             for t in eligible)}
    return summary


@contextmanager
def memory_ppm():
    # cam selects its PPM writer by suffix. The symlink points at an inherited
    # anonymous descriptor. Even a crash cannot leave a photograph in the directory.
    with tempfile.TemporaryDirectory(prefix="g9209-cam-", dir="/dev/shm") as directory:
        fd = os.memfd_create("g9209-last-frame", os.MFD_CLOEXEC)
        try:
            path = Path(directory) / "last.ppm"
            path.symlink_to(f"/proc/self/fd/{fd}")
            yield path, fd
        finally:
            os.close(fd)


def read_ppm(fd, size):
    width, height = size
    header = f"P6\n{width} {height}\n255\n".encode()
    require(os.pread(fd, len(header), 0) == header and
            os.fstat(fd).st_size == len(header) + width * height * 3, "invalid PPM output")
    # Inspect the central 128x128 without making another copy of a 48 MB still.
    start = len(header) + 3 * ((height // 2 - 64) * width + width // 2 - 64)
    rgb = b"".join(os.pread(fd, 128 * 3, start + y * width * 3) for y in range(128))
    require(len(rgb) == 128 * 128 * 3, "short PPM read")
    channels = [sorted(rgb[i::3]) for i in range(3)]
    return {f"p{p}": [c[len(c) * p // 100] for c in channels] for p in (10, 50, 90)}


def export_chart(fd, path):
    """Publish only the checked final frame, privately and without replacing an existing file."""
    digest = hashlib.sha256()
    size = os.fstat(fd).st_size
    with tempfile.NamedTemporaryFile(dir=path.parent, prefix=".g9209-chart-") as out:
        offset = 0
        while offset < size:
            chunk = os.pread(fd, min(size - offset, 1024 * 1024), offset)
            require(chunk, "short chart read")
            out.write(chunk)
            digest.update(chunk)
            offset += len(chunk)
        out.flush()
        os.link(out.name, path)
    return digest.hexdigest()


def check(prefix, side, mode, camera, count, controls=None, expected_ccm=None, black=64, chart=None):
    if chart is not None:
        require(side == "front" and count >= 8 and controls and
                {"ExposureTime", "AnalogueGain", "ColourGains"} <= controls.keys() and
                controls.get("AeEnable") is False and controls.get("AwbEnable") is False,
                "chart export requires a front capture with fixed exposure, gain and WB")
        require(chart.suffix == ".ppm" and chart.parent.is_dir() and not os.path.lexists(chart),
                "chart export needs a new .ppm file in an existing directory")
    target(side, False)
    size = SIZES[side][mode]
    role = "still" if mode == "full" else "viewfinder"
    stream = f"role={role},width={size[0]},height={size[1]},pixelformat=BGR888"
    env = {"LC_ALL": "C", "PATH": "/usr/bin:/bin", "LIBCAMERA_LOG_NO_COLOR": "1",
           "LD_LIBRARY_PATH": str(prefix / "lib"),
           "LIBCAMERA_IPA_MODULE_PATH": str(prefix / "lib/libcamera"),
           "LIBCAMERA_IPA_CONFIG_PATH": str(prefix / "share/libcamera/ipa"),
           "LIBCAMERA_IPA_PROXY_PATH": str(prefix / "libexec/libcamera")}

    def cam(args, fds=()):
        result = subprocess.run([prefix / "bin/cam", *args], pass_fds=fds, env=env,
                                text=True, capture_output=True, timeout=90)
        require(not result.returncode and not re.search(
            r"\b(ERROR|FATAL)\b|failed to write PPM|failed to open ppm", result.stderr, re.I),
            f"cam failed ({result.returncode}) {result.stderr[-1000:]}")
        return result.stdout

    info = cam(["--list-properties", "--list-controls", "--info", "-c", camera, "-s", stream])
    stable = profile(info, side, size)
    report = {"side": side, "id": stable, "mode": mode, "size": size, "frames": 0}
    if count:
        target(side, True)
        counters(side, running=False)
        with memory_ppm() as (path, fd):
            args = ["-c", stable, "-s", stream, "--metadata", f"--capture={count}", f"--file={path}"]
            if controls:
                script = path.parent / "controls.yaml"
                script.write_text(capture_script(controls))
                args.append(f"--script={script}")
                report["requested"] = controls
            log = cam(args, (fd,))
            _, done, discarded = counters(side, running=False, minimum=count)
            report.update(receiverFrames=done, discardFrames=discarded, shutdownStatus=0)
            require(f"Using camera {stable} as cam0" in log.splitlines(), "camera ID changed")
            report.update(stream_report(log, side, size, count, controls, expected_ccm, black))
            report["centreRGB"] = read_ppm(fd, size)
            if "singleAF" in report:
                report["singleAF"]["cachedFocusCode"] = cached_focus()
                require(counters(side, running=False, minimum=count) == (0, done, discarded),
                        "receiver changed during focus readback")
            if chart is not None:
                report["chartSha256"] = export_chart(fd, chart)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("side", choices=MODELS)
    parser.add_argument("mode", choices=("preview", "1080p", "full"), help="1080p selects the front desktop crop")
    parser.add_argument("camera", help="camera ID or 1-based index reported by cam -l")
    parser.add_argument("--frames", type=int, default=0, help="2 to 120, default 0 checks properties only")
    parser.add_argument("--mains", type=int, choices=MAINS, help="request 50 or 60 Hz flicker reduction")
    parser.add_argument("--exposure-us", type=int, help="fixed shutter with --gain, at least 8 frames")
    parser.add_argument("--gain", type=float, help="fixed analogue gain from 1 to 16")
    parser.add_argument("--wb", type=float, nargs=2, metavar=("RED", "BLUE"), help="fixed R and B gains")
    parser.add_argument("--ev", type=float, help="automatic exposure compensation from -2 to 2")
    parser.add_argument("--af-once", action="store_true", help="trigger one rear preview AF scan, 110 to 120 frames")
    parser.add_argument("--expect-front-ccm", type=Path, help="verify an explicitly staged front fit report")
    parser.add_argument("--expect-black", type=int, default=64, help="expected RAW10 pedestal, default 64")
    parser.add_argument("--chart-ppm", type=Path, help="save one front chart to a new private .ppm after checks")
    args = parser.parse_args()
    if args.frames and not 2 <= args.frames <= 120:
        parser.error("--frames must be 0 or 2 to 120")
    try:
        require(0 <= args.expect_black <= 128, "invalid expected black level")
        expected = None
        if args.expect_front_ccm:
            require(args.side == "front" and args.frames, "matrix check requires a front capture")
            fit = json.loads(args.expect_front_ccm.read_text())
            expected = fit.get("s5k4e6Matrix") if isinstance(fit, dict) else None
            require(isinstance(expected, list) and len(expected) == 9 and all(
                type(v) in (int, float) and math.isfinite(v) for v in expected), "invalid front fit report")
        controls = settings(args.side, args.mode, args.frames, args.mains, args.exposure_us,
                            args.gain, args.wb, args.ev, args.af_once)
        report = check(Path(__file__).resolve().parents[1], args.side, args.mode,
                       args.camera, args.frames, controls, expected, args.expect_black, args.chart_ppm)
        print(json.dumps(report, ensure_ascii=False, allow_nan=False))
    except (OSError, ValueError, TypeError, subprocess.TimeoutExpired) as err:
        parser.exit(1, f"Capture check stopped: {err}\n")


if __name__ == "__main__":
    main()
