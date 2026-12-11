#!/usr/bin/env python3
"""Build and check an optional PipeWire 1.4.2 libcamera SPA plugin in a private stage."""
import argparse
import ast
import configparser
import hashlib
import os
from pathlib import Path
import platform
import shutil
import subprocess

HERE = Path(__file__).resolve().parent
SHA256 = "aa9098001e1bc2f7742140727e19bcd57812b686840923afda2be6c227b88bf0"


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(*argv, **kwargs):
    subprocess.run(argv, check=True, **kwargs)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tarball", type=Path, help="Debian pipewire_1.4.2.orig.tar.bz2")
    parser.add_argument("prefix", type=Path, help="staged libcamera opt/g9209-camera")
    parser.add_argument("output", type=Path, help="new output directory")
    parser.add_argument("--cross-file", type=Path, help="libcamera ARM64 Meson cross file")
    args = parser.parse_args()
    if digest(args.tarball) != SHA256:
        parser.error("not the verified PipeWire 1.4.2 source archive")
    prefix = args.prefix.resolve()
    lib = prefix / "lib"
    camera = lib / "libcamera.so.0.4.0"
    if not camera.is_file() or "AArch64" not in subprocess.check_output(["readelf", "-h", camera], text=True):
        parser.error("need a staged ARM64 libcamera 0.4.0")
    env = dict(os.environ)
    cc, cxx, cflags, cxxflags, ldflags = "gcc", "g++", [], [], []
    emulator = []
    if args.cross_file:
        cfg = configparser.ConfigParser(interpolation=None)
        with args.cross_file.open() as fp:
            cfg.read_file(fp)
        if ast.literal_eval(cfg["host_machine"]["cpu_family"]) != "aarch64":
            parser.error("need aarch64 cross compiler")
        cc, cxx = (ast.literal_eval(cfg["binaries"][k]) for k in ("c", "cpp"))
        cflags, cxxflags, ldflags = (ast.literal_eval(cfg["built-in options"][k])
                                    for k in ("c_args", "cpp_args", "cpp_link_args"))
        sysroot = Path(ast.literal_eval(cfg["properties"]["sys_root"]))
        emulator = ["qemu-aarch64", "-L", sysroot, "-E",
                    f"LD_LIBRARY_PATH={lib}:{sysroot}/usr/lib/aarch64-linux-gnu"]
    else:
        if platform.machine() != "aarch64":
            parser.error("use --cross-file when building outside arm64")
        env["LD_LIBRARY_PATH"] = str(lib)
    out = args.output.resolve()
    out.mkdir(mode=0o700)
    src = out / "src"
    src.mkdir()
    run("tar", "--no-same-owner", "--strip-components=1", "-xf", args.tarball, "-C", src)
    patch = HERE.parents[1] / "patches/camera/pipewire-1.4.2-g9209-srgb.patch"
    run("patch", "--batch", "--fuzz=0", "-d", src, "-p1", "-i", patch)
    plugin = src / "spa/plugins/libcamera"
    # No optional config.h feature is needed by these four translation units.
    (out / "config.h").write_text("/* SPA libcamera standalone build */\n")
    # Keep the host's private staging path out of __FILE__ diagnostics.
    flags = [f"-ffile-prefix-map={src}=pipewire-1.4.2", f"-ffile-prefix-map={prefix}=/opt/g9209-camera",
             "-O2", "-fPIC", "-fvisibility=hidden", "-D_GNU_SOURCE", "-I" + str(out),
             "-I" + str(plugin), "-I" + str(src / "spa/include"), "-I" + str(prefix / "include/libcamera")]
    cpp = [cxx, *cxxflags, "-std=gnu++17", *flags]
    objects = []
    for name in ("libcamera.c", "libcamera-manager.cpp", "libcamera-device.cpp", "libcamera-source.cpp"):
        obj = out / (name + ".o")
        compiler = [cc, *cflags, "-std=gnu11", *flags] if name.endswith(".c") else cpp
        run(*compiler, "-c", plugin / name, "-o", obj)
        objects.append(obj)
    stage = out / "stage"
    root = stage / "opt/g9209-camera"
    module = root / "lib/spa-0.2/libcamera/libspa-libcamera.so"
    module.parent.mkdir(parents=True)
    link = [*ldflags, "-Wl,-z,defs,-z,relro,-z,now", "-L" + str(lib), "-Wl,-rpath-link," + str(lib),
            "-lcamera", "-lcamera-base", "-pthread"]
    run(cxx, "-shared", *objects, *link, "-o", module)
    doc = root / "share/doc/g9209-spa"
    doc.mkdir(parents=True)
    for name in ("COPYING", "LICENSE"):
        shutil.copyfile(src / name, doc / name)
    credits = set()
    for path in plugin.glob("libcamera*"):
        if path.is_file():
            credits.update(line.strip(" /*") for line in path.read_text().splitlines()
                           if "SPDX-FileCopyrightText:" in line)
    (doc / "AUTHORS").write_text("\n".join(sorted(credits)) + "\n")
    test = out / "test-spa"
    run(*cpp, "-UNDEBUG", HERE / "test-spa.cpp", *objects[:-1], *link, "-ldl", "-o", test)
    run(*emulator, test, module, env=env, timeout=60)
    if "AArch64" not in subprocess.check_output(["readelf", "-h", module], text=True):
        raise RuntimeError("wrong SPA architecture")
    (out / "files.sha256").write_text("".join(
        f"{digest(f)}  {f.relative_to(stage)}\n" for f in sorted(root.rglob("*")) if f.is_file()))
    archive = out / "g9209-pipewire-1.4.2-srgb-arm64.tar.zst"
    run("tar", "--sort=name", "--mtime=@0", "--owner=0", "--group=0", "--zstd", "-cf", archive,
        "-C", stage, "opt/g9209-camera")
    print(digest(archive), archive)


if __name__ == "__main__":
    main()
