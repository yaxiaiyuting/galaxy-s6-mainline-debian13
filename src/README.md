# 内核源码（不进 git）

```
linux-7.4-rc5/        7.4.0-rc5 完整源码树（1.8 GB，103,725 文件）
linux-7.4-rc5.tar.gz  原始压缩包（263 MB，可删）
```

**获取方式：** 7.4 还在 RC 阶段，kernel.org 的 cdn **没有** tar 包，只能用 git tag：

```bash
git clone --depth 1 --branch v7.4-rc5 https://github.com/torvalds/linux.git linux-7.4-rc5
# 或
curl -L -o linux-7.4-rc5.tar.gz https://codeload.github.com/torvalds/linux/tar.gz/refs/tags/v7.4-rc5
```

版本：`VERSION=7 PATCHLEVEL=4 SUBLEVEL=0 EXTRAVERSION=-rc5`，NAME="Baby Opossum Posse"

迁移说明见 `../docs/交接文档-Linux7.4rc5迁移-20261204.md`（含实测兼容性报告）。

## 构建 SM-G9209 的 7.4-rc5 移植版

移植以本机 `linux-6.6` 的 p412 源码为基线。6.6 的 DTB 和 uniLoader 实际拷贝的 `Image` 字节均与 `boot-p412-working.img` 一致。7.4-rc5 的补丁包含这棵源码里已有的 PCIe 时钟和 MSI 修复。brcmfmac 的空接口保护沿用 7.4-rc5 自带实现。

从项目根目录执行以下命令，在新的源码和构建目录中复现。

```bash
(
    set -eu
    project=$PWD
    kernel=$project/src/linux-7.4-rc5-g9209-rebuild
    build=$project/src/linux-7.4-rc5-g9209-rebuild-out
    firmware=$kernel/drivers/net/wireless/broadcom/brcm80211/brcmfmac/firmware/brcm

    mkdir "$kernel" "$build"
    cp -a --reflink=auto "$project/src/linux-7.4-rc5/." "$kernel/"
    patch --fuzz=0 -d "$kernel" -p1 < "$project/patches/0001-linux-7.4-rc5-g9209-port.patch"

    install -Dm644 "$project/firmware/brcm/brcmfmac4358-pcie.bin" "$firmware/brcmfmac4358-pcie.bin"
    install -Dm644 "$project/firmware/brcm/brcmfmac4358-pcie.txt" "$firmware/brcmfmac4358-pcie.txt"
    cp "$project/configs/g9209-7.4-rc5.config" "$build/.config"

    make -C "$kernel" O="$build" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- olddefconfig
    make -C "$kernel" O="$build" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j"$(nproc)" \
        Image exynos/exynos7420-zeroflte.dtb modules
)
```

配置保留 4 KiB 页、39 位 VA、LZ4 zram 和自写板级驱动。为适配 BOOT 容量，配置启用了 RELR 重定位压缩和 `-Os`，将 CPU 数上限设为 Exynos7420 的 8 核，并关闭 Xen。Type-C 支持已关闭，以便将 Exynos USB DRD PHY 保持为内建驱动。显示保留 7.4-rc5 自带的 simpledrm 和移植后的 DECON7，`exynosdrm` 与 `snd-soc-zeroflte` 随模块安装。旧触摸实验 DTS 与 p412 的供电标签及 PMIC 总线冲突，本轮交付 p412 使用的 `exynos7420-zeroflte.dtb`。

## 打包与验证

`CONFIG_G9209_P412_LOADER_ABI=y` 将四个诊断记录放在 p412 uniLoader 使用的物理地址。完整 `Image` 必须在 22,786,056 字节以内，DTB 必须在 40,960 字节以内，后面紧接 uniLoader 自带的 gzip 数据。

```bash
(
    set -eu
    build=src/linux-7.4-rc5-g9209-rebuild-out
    image=$build/arch/arm64/boot/Image
    dtb=$build/arch/arm64/boot/dts/exynos/exynos7420-zeroflte.dtb
    boot=$build/boot-g9209-7.4-rc5.img

    test "$(stat -c %s "$image")" -le 22786056
    test "$(stat -c %s "$dtb")" -le 40960
    python3 tools/g9209-mkboot.py --base boot-images/boot-p412-working.img \
        --image "$image" --dtb "$dtb" --out "$boot"
    python3 tools/g9209-mkboot.py --base "$boot" --check
)
```

本次验证产物在 `src/linux-7.4-rc5-g9209-build/`。`Image` 为 22,722,568 字节，DTB 为 40,373 字节。BOOT 镜像通过了独立的字节布局和 Samsung SHA-1 校验，`g9209-7.4-rc5-modules.tar.zst` 含同版本的 523 个模块。QEMU 中内核运行到了用户态 `/init`，从 `0x90000000` 进入时通过了探针检查点 1、4、6、9、12、26 的返回测试。真机启动和外设验证待完成。

## SM-G9209 前后摄与 GNOME 相机

前摄基线已经在真机出帧。后摄已验证 73C2 启动和 S5K2P2 两档帧计数，DMA 取流仍待排障。双摄候选模块、色彩管理、分步诊断和验收记录见 [摄像头适配说明](../drivers/camera/README.md)。以下 BOOT 构建步骤只描述已验证的前摄基线。

### 构建

前摄补丁以本项目正在使用的 7.4-rc5 板级树 `src/g9209-inst` 和 `src/g9209-inst-build/.config` 为基线。在已应用补丁的源码树上，从合并配置开始执行。

```bash
project=$PWD
kernel=$project/src/g9209-inst
build=$project/src/linux-7.4-rc5-g9209-camera-rebuild
mkdir -p "$build"
patch --fuzz=0 -d "$kernel" -p1 < patches/camera/0001-g9209-front-camera.patch

"$kernel/scripts/kconfig/merge_config.sh" -m -O "$build" \
    "$project/src/g9209-inst-build/.config" "$project/configs/g9209-camera.config"
make -C "$kernel" O="$build" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- olddefconfig
make -C "$kernel" O="$build" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j"$(nproc)" \
    Image exynos/exynos7420-zeroflte.dtb modules
```

按上文流程打包 BOOT，模块安装目录由 `make kernelrelease` 给出。实测镜像为 `boot-images/boot-g9209-7.4-rc5-camera.img`，对应内核 `7.4.0-rc5-dirty-camera`，其中 Image 为 22,726,664 字节，DTB 为 40,783 字节。BOOT 通过 Samsung SHA-1 校验，并在 SM-G9209 刷入后通过整分区 SHA-256 回读校验。刷前镜像保存在 `backups/camera-20261210/boot-before-camera.img`。

### 固件与桌面

`g9209-camera-firmware.py` 验证输入 ISP 固件的 SHA-256，并从 `fimc_is_fw2_2p2.bin` 提取两种 S5K4E6 EVT1 模式和两种 S5K2P2 F0 模式。前摄基线只需要前两个文件。双摄候选包还需要原厂 `companion_fw_2p2_evt1.bin`。旧的 `--rear-tables` 导出 0xc7 分支，只用于分析。

```bash
python3 tools/g9209-camera-firmware.py /path/to/fimc_is_fw2_2p2.bin out/front
python3 tools/g9209-camera-firmware.py --rear /path/to/fimc_is_fw2_2p2.bin out/rear
```

`src/linux-7.4-rc5-g9209-camera-build/` 保存前摄基线 `g9209-camera-modules.tar.zst` 和 `g9209-libcamera-0.4.0-arm64.tar.zst`。双摄候选包另存。libcamera 安装前缀为 `/opt/g9209-camera`。从 Debian 13 arm64 环境重编时，对干净的 libcamera v0.4.0 应用 [双摄补丁](../patches/camera/libcamera-0.4.0-exynos7420.patch)，配置 `--prefix=/opt/g9209-camera --libdir=lib -Dpipelines=simple,uvcvideo -Dipas=simple -Dcam=enabled`。构建环境需提供 OpenSSL 命令和 libcrypto 或 GnuTLS 开发库，Meson 会在安装阶段生成与 IPA 文件匹配的签名。

将 [udmabuf 权限规则](../rootfs/camera/70-g9209-camera.rules) 装到设备的 `/etc/udev/rules.d/`。将同一份 [libcamera 服务配置](../rootfs/camera/50-g9209-libcamera.conf) 装到 `/etc/systemd/user/pipewire.service.d/` 和 `/etc/systemd/user/wireplumber.service.d/`，然后在桌面会话内重新加载 systemd 用户配置并重启两个服务。WirePlumber 枚举摄像头，PipeWire 打开相同的 libcamera 设备并运行经签名验证的 SoftISP。触控复位使用 [更新后的触控脚本](../rootfs/touch-power/g9209-touch-power.sh)，因为新增 I²C 总线可能改变 STMFTS 的总线编号。

双摄候选还提供 [可选的 sRGB 服务配置](../rootfs/camera/60-g9209-camera-srgb.conf)，配套使用独立构建的 PipeWire 1.4.2 摄像头插件。ARM64 模拟已验证色彩声明、六种 RGB 排列和事件队列，主机 GStreamer 已用合成图验证 JPEG 方向和色块。设备恢复后须先检查旧故障日志，再验证四档时序、前后摄取流、桌面切换和成片。构建步骤及色卡、防抖对照方法见 [双摄验收记录](../drivers/camera/README.md)。

### 前摄基线实机结果

| 路径 | 验证结果 |
| --- | --- |
| V4L2 RAW10 | 1304×980 和 2608×1960 各连续取得 5 帧。逐像素扫描确认帧有有效的 10 位图像数据，缓冲无错误标志 |
| libcamera SoftISP | RGB888 持续出帧，1300×980 流约 30 fps。通用调校在流启动时可能有约两帧黑画面 |
| GNOME Snapshot 48.0.1 | PipeWire 前摄到应用的链路处于 `active`，协商 1920×1080 RGBA、30 fps。真机中断计数增长，SoftISP 确认完成帧处理 |
| 板级回归 | 20 路 S2MPB02 稳压器及 3 条摄像头 I²C 总线注册，Wayland 会话已启动，STMFTS 控制器读取及基带服务检查通过 |

前摄接收链使用 CSIS v3.4。CSIS1 与 BNS_B 分别由 CC PLL 提供约 177.33 MHz 与 532 MHz，避免原选钟下观察到的 FLITE FIFO 溢出。前摄启动时仅操作独立的 M0S2，并在捕获期间旁路摄像头 SYSMMU，停止时恢复其状态。后摄的 CSIS0/FLITE0、自动对焦、防抖和双摄色彩仍待实机验收。
