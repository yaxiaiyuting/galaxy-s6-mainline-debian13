#!/usr/bin/env python3
"""Verify a staged libcamera v0.4.0 build without installing it or opening a camera."""

import argparse
import ast
import configparser
import os
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent


def run_tests(source, build, prefix, cross_file, work, chart_matrices, desktop_spa=None):
    sys.dont_write_bytecode = True
    import capture_check

    ipa = prefix / "lib/libcamera/ipa_soft_simple.so"
    lib = prefix / "lib"
    simple = source / "src/ipa/simple"
    flags = ["-std=c++17", "-O2", "-UNDEBUG", "-I" + str(source / "include")]
    for name in ("test-softisp", "test-autofocus"):
        executable = work / name
        subprocess.run(["g++", *flags, "-Wall", "-Wextra", "-Werror",
                        "-I" + str(simple), "-I" + str(simple / "algorithms"),
                        HERE / (name + ".cpp"), "-o", executable], check=True)
        subprocess.run([executable], check=True)

    compiler, cxxflags, ldflags = "g++", [], []
    libs = f"{lib}:{lib / 'libcamera'}"
    emulator = []
    env = dict(os.environ, LIBCAMERA_LOG_NO_COLOR="1", LC_ALL="C")
    if cross_file:
        # Read a Meson file with literal strings/arrays, never execute shell fragments.
        cfg = configparser.ConfigParser(interpolation=None)
        with cross_file.open() as fp:
            cfg.read_file(fp)
        compiler = ast.literal_eval(cfg["binaries"]["cpp"])
        opts = cfg["built-in options"]
        cxxflags = ast.literal_eval(opts["cpp_args"])
        ldflags = ast.literal_eval(opts["cpp_link_args"])
        sysroot = Path(ast.literal_eval(cfg["properties"]["sys_root"]))
        if ast.literal_eval(cfg["host_machine"]["cpu_family"]) != "aarch64":
            raise ValueError("cross tests require an aarch64 Meson file")
        libs += f":{sysroot}/usr/lib/aarch64-linux-gnu"
        emulator = ["qemu-aarch64", "-L", sysroot, "-E", "LD_LIBRARY_PATH=" + libs]
    else:
        env["LD_LIBRARY_PATH"] = libs

    subprocess.run([*emulator, build / "src/apps/ipa-verify/ipa_verify", ipa],
                   env=env, check=True)
    test = work / "test-ipa"
    subprocess.run([compiler, *cxxflags, *flags, "-DLIBCAMERA_BASE_PRIVATE",
                    "-include", "config.h", "-I" + str(build), "-I" + str(build / "include"),
                    "-I" + str(source / "src/libcamera/software_isp"),
                    "-I" + str(source / "src/libcamera/pipeline/simple"),
                    "-I" + str(source / "src/apps/cam"),
                    "-I" + str(source / "src/apps/common"), source / "src/apps/common/ppm_writer.cpp",
                    HERE / "test-ipa.cpp", "-o", test, *ldflags, "-L" + str(lib),
                    "-Wl,-rpath-link," + str(lib), "-lcamera", "-lcamera-base", "-lyaml", "-lpthread"],
                   check=True)
    fine = work / "fine"
    fine.mkdir()
    # Feed the checker output to cam's actual parser and the signed IPA.
    scripts = {"front-1080": capture_check.settings("front", "1080p", 12, exposure_us=32964, gain=1),
               "rear-af": capture_check.settings("rear", "preview", 110, exposure_us=2688, gain=1, af_once=True),
               "manual": capture_check.settings("front", "preview", 12, exposure_us=10000, gain=2.02,
                                                wb=[1.6, 2.0]),
               "mains": capture_check.settings("rear", "preview", 24, mains=60, ev=-0.5)}
    for name, controls in scripts.items():
        (fine / (name + ".yaml")).write_text(capture_check.capture_script(controls))
    for model in ("s5k4e6", "s5k2p2"):
        tuning = (prefix / f"share/libcamera/ipa/simple/{model}.yaml").read_text()
        if tuning.count("blackLevel: 4096") != 1:
            raise ValueError(f"unexpected base black level for {model}")
        (fine / f"{model}.yaml").write_text(tuning.replace("blackLevel: 4096", "blackLevel: 4288"))
    chart_args = [fine]
    if chart_matrices:
        import test_chart
        test_chart.prepare(work, chart_matrices)
        chart_args.append(work)
    run = subprocess.run([*emulator, test, prefix / "share/libcamera/ipa/simple", *chart_args, ipa],
                         env=env, capture_output=True, text=True, timeout=180)
    scans = {272: [], 336: []}
    for line in run.stdout.splitlines():
        if not line.startswith("AF_SAMPLE "):
            print(line)
            continue
        target, seq, state, score, position = map(int, line.split()[1:])
        scans[target].append(dict(seq=seq, afState=state, focusFoM=score, position=position))
    # memfd has no DMA_BUF_IOCTL_SYNC. Real coherence is covered by the phone test.
    messages = run.stderr.splitlines()
    expected = [line for line in messages if "DmaBufAllocator" in line and
                "Unable to sync dma fd" in line and "Inappropriate ioctl for device" in line]
    other = [line for line in messages if line not in expected]
    print(f"memfd-only DMA sync messages (ENOTTY) {len(expected)}")
    for line in other:
        print(line)
    run.check_returncode()
    if any("ERROR" in line or "FATAL" in line for line in other):
        raise RuntimeError("unexpected libcamera errors")
    for target, samples in scans.items():
        if [s["seq"] for s in samples] != list(range(110)):
            raise ValueError("incomplete single AF trace")
        result = capture_check.focus_report(samples)
        locked = samples[result["scanningFrames"]:]
        if any(s["position"] != target for s in locked):
            raise ValueError("simulated lens command drifted while reporting focus")
        print(f"Single AF trace at {target} passed capture checker {result}")
    if chart_matrices:
        test_chart.verify(work)
        def render(mode, directory, fixture):
            result = subprocess.run([*emulator, test, "--chart-" + mode, directory, fixture, ipa],
                                    env=env, capture_output=True, text=True, timeout=30)
            if result.returncode:
                raise RuntimeError(result.stderr[-1600:])
            if mode == "reject":
                if "Rejected invalid colour tuning" not in result.stdout:
                    raise RuntimeError("invalid tuning was not rejected")
            else:
                for line in result.stderr.splitlines():
                    if "DmaBufAllocator" in line and "Unable to sync dma fd" in line and \
                            "Inappropriate ioctl for device" in line:
                        continue
                    if "ERROR" in line or "FATAL" in line:
                        raise RuntimeError(line)
            return result.stdout

        test_chart.verify_front_fit(work, prefix / "share/libcamera/ipa/simple", render)
        if desktop_spa:
            import test_desktop
            test_desktop.check(work, desktop_spa.resolve(), emulator, env)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="patched libcamera tree")
    parser.add_argument("build", type=Path, help="matching Meson build directory")
    parser.add_argument("prefix", type=Path, help="staged opt/g9209-camera directory")
    parser.add_argument("--cross-file", type=Path, help="aarch64 Meson file for QEMU")
    parser.add_argument("--chart-matrices", type=Path, help="also test PPM colour using calibrate.py matrices JSON")
    parser.add_argument("--desktop-spa", type=Path, help="optional matching build-spa.py output for GStreamer JPEG tests")
    args = parser.parse_args()
    if args.desktop_spa and not args.chart_matrices:
        parser.error("--desktop-spa needs --chart-matrices")
    with tempfile.TemporaryDirectory(prefix="g9209-isp-") as work:
        run_tests(args.source.resolve(), args.build.resolve(), args.prefix.resolve(),
                  args.cross_file, Path(work), args.chart_matrices, args.desktop_spa)


if __name__ == "__main__":
    main()
