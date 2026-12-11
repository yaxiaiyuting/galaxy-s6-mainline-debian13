#!/bin/bash
# Build and test a standalone libcamera bundle. The staging tree stays local.
set -euo pipefail
if (( $# < 2 || $# > 3 )); then
    echo "Usage: $0 <libcamera-v0.4.0.tar.gz> <new output dir> [aarch64 Meson cross-file]" >&2
    exit 2
fi
repo=$(realpath "$(dirname "$0")/../..")
tarball=$(realpath "$1")
cross=()
if [[ -n ${3:-} ]]; then
    cross=(--cross-file "$(realpath "$3")")
elif [[ $(uname -m) != aarch64 ]]; then
    echo "Provide an ARM64 cross file when building on another architecture" >&2
    exit 2
fi
# The Meson build directory contains a generated private IPA signing key.
mkdir -m 700 "$2"
out=$(realpath "$2")
src="$out/src"
build="$out/build"
prefix="$out/stage/opt/g9209-camera"
mkdir "$src"
tar --no-same-owner --strip-components=1 -xaf "$tarball" -C "$src"
grep -Eq "^[[:space:]]*version[[:space:]]*:[[:space:]]*'0\\.4\\.0'" "$src/meson.build"
patch --batch --forward --fuzz=0 -d "$src" -p1 \
    < "$repo/patches/camera/libcamera-0.4.0-exynos7420.patch"
meson setup "$build" "$src" "${cross[@]}" --buildtype=release \
    --prefix=/opt/g9209-camera --libdir=lib -Dpipelines=simple,uvcvideo -Dipas=simple \
    -Dcam=enabled -Dqcam=disabled -Dlc-compliance=disabled -Dpycamera=disabled \
    -Dgstreamer=disabled -Ddocumentation=disabled -Dtracing=disabled \
    -Dudev=enabled -Dwerror=true -Doptimization=2
grep -q '^#define HAVE_IPA_PUBKEY 1' "$build/config.h"
ninja -C "$build" -j"${JOBS:-6}"
DESTDIR="$out/stage" meson install -C "$build"
install -m 0755 "$repo/tools/camera/"{capture_check,snapshot_check}.py "$prefix/bin/"
install -m 0644 "$repo/tools/camera/receiver_status.py" "$prefix/bin/"
python3 "$repo/tools/camera/test-capture-check.py"
python3 "$repo/tools/camera/test-snapshot-check.py"
if [[ -n ${LIBEVENT_DIR:-} ]]; then
    # Some minimal phone root filesystems lack cam's optional libevent libraries.
    for name in libevent{,_core,_pthreads}-2.1.so.7; do
        install -m 0644 "$LIBEVENT_DIR/$name" "$prefix/lib/$name"
    done
fi
grep -q AArch64 <<< "$(readelf -h "$prefix/bin/cam")"
ipa="$prefix/lib/libcamera/ipa_soft_simple.so"
openssl pkey -in "$build/src/ipa-priv-key.pem" -pubout -out "$out/ipa-public.pem"
openssl dgst -sha256 -verify "$out/ipa-public.pem" -signature "$ipa.sign" "$ipa"
chart=()
if [[ -n ${CAMERA_CHART_MATRICES:-} ]]; then
    chart=(--chart-matrices "$CAMERA_CHART_MATRICES")
fi
python3 "$repo/tools/camera/test-libcamera.py" "$src" "$build" "$prefix" "${cross[@]}" "${chart[@]}" \
    | tee "$out/ipa.log"
archive="$out/g9209-libcamera-0.4.0-colour-arm64.tar.zst"
(
    cd "$out/stage"
    find opt/g9209-camera -type f -print0 | sort -z | xargs -0 sha256sum > "$out/files.sha256"
    tar --sort=name --owner=0 --group=0 --zstd -cf "$archive" opt/g9209-camera
)
sha256sum "$archive"
