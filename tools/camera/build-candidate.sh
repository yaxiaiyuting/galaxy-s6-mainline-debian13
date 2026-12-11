#!/bin/bash
# Build a local staging archive. Nothing is installed on the phone or flashed.
set -euo pipefail

if [[ $# != 2 ]]; then
    echo "Usage: $0 <stock camera directory> <new output directory>" >&2
    exit 2
fi

repo=$(realpath "$(dirname "$0")/../..")
stock=$(realpath "$1")
kernel=${KERNEL_SRC:-"$repo/src/g9209-inst"}
build=${KERNEL_BUILD:-"$repo/src/linux-7.4-rc5-g9209-camera-build"}
cross=${CROSS_COMPILE:-aarch64-linux-gnu-}
release=$(cat "$build/include/config/kernel.release")
[[ $release == *-camera && -s $build/Module.symvers ]] || {
    echo "Use the configured SM-G9209 camera build and its matching Module.symvers" >&2
    exit 1
}
mkdir "$2"
out=$(realpath "$2")
stage="$out/stage"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/host/drivers/media/"{i2c,platform/samsung} "$work/rear" \
    "$stage/lib/firmware/samsung" "$stage/modules/$release" "$stage/bin"

# Leave the running kernel tree unchanged. Rebuild both sides of the capture ABI.
host=drivers/media/platform/samsung/exynos7420-cam.c
front=drivers/media/i2c/s5k4e6.c
for path in "$host" "$front"; do
    cp "$kernel/$path" "$work/host/$path"
done
if ! grep -Fq 'static DEVICE_ATTR_RO(g9209_frame_counts);' "$work/host/$host"; then
    patch -d "$work/host" --batch --forward --fuzz=0 -p1 < "$repo/patches/camera/0002-g9209-rear-receiver.patch"
fi
if ! grep -Eq '^#define S5K4E6_MBUS_CODE[[:space:]]+MEDIA_BUS_FMT_SGRBG10_1X10$' "$work/host/$front"; then
    patch -d "$work/host" --batch --forward --fuzz=0 -p1 < "$repo/patches/camera/0004-g9209-front-bayer-order.patch"
fi
"$repo/tools/camera/test-receiver.sh" "$work/host/$host"
"$repo/tools/camera/test-sensor-modes.sh" "$work/host/$front"
cp "$work/host/$host" "$work/host/$front" "$work/host/"
printf 'obj-m := exynos7420-cam.o s5k4e6.o\n' > "$work/host/Makefile"
cp "$repo"/drivers/camera/{Makefile,*.c,*.h} "$work/rear/"
for target in host rear; do
    make -C "$build" M="$work/$target" ARCH=arm64 CROSS_COMPILE="$cross" W=1 -j4 modules
    for module in "$work/$target"/*.ko; do
        [[ $(modinfo -F vermagic "$module") == "$release "* ]]
        install -m 0644 "$module" "$stage/modules/$release/"
    done
done
"${cross}gcc" -std=gnu11 -O2 -static -Wall -Wextra -Werror \
    "$repo/tools/camera/g9209-camera-check.c" -lm -o "$stage/bin/g9209-camera-check"
"${HOSTCC:-cc}" -std=gnu11 -O2 -Wall -Wextra -Werror "$repo/tools/camera/test-raw.c" -lm -o "$work/test-raw"
"$work/test-raw"
python3 -B "$repo/tools/camera/test-calibrate.py" "$work/test-raw"
install -m 0755 "$repo/tools/camera/rear-sensor-check.py" "$stage/bin/"
sed -n 's/^#define UTS_VERSION "\(.*\)"$/\1/p' "$build/include/generated/utsversion.h" \
    > "$stage/bin/kernel-version"
test -s "$stage/bin/kernel-version"
fw="$stage/lib/firmware/samsung"
python3 "$repo/tools/g9209-camera-firmware.py" "$stock/fimc_is_fw2_2p2.bin" "$fw"
python3 "$repo/tools/g9209-camera-firmware.py" --rear "$stock/fimc_is_fw2_2p2.bin" "$fw"
install -m 0644 "$stock/companion_fw_2p2_evt1.bin" "$fw/"
python3 "$repo/tools/camera/check-firmware.py" "$fw"
(
    cd "$stage"
    find modules lib bin -type f -print0 | sort -z | xargs -0 sha256sum > SHA256SUMS
    sha256sum --check SHA256SUMS
    python3 "$repo/tools/camera/test-sensor-check.py" "$stage"
    tar --sort=name --owner=0 --group=0 --zstd -cf "$out/g9209-dual-camera-candidate.tar.zst" \
        SHA256SUMS modules lib bin
)
sha256sum "$out/g9209-dual-camera-candidate.tar.zst"
