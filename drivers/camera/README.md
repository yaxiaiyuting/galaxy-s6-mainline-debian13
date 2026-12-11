# SM-G9209 前后摄适配与验收

更新于 2026-12-11。适用设备为 Galaxy S6 SM-G9209，板级内核为 `7.4.0-rc5-dirty-camera`。本目录的后摄驱动与新版接收器、libcamera 都是候选版本，尚未在手机上整体部署。前摄基线构建与 GNOME 配置见 [src/README.md](../../src/README.md#sm-g9209-前后摄与-gnome-相机)。

## 实机证据与当前阻碍

| 项目 | 已验证 | 尚待验证 |
| --- | --- | --- |
| 前摄 S5K4E6 | 旧版 V4L2 在 1304×980、2608×1960 各取 5 帧 RAW10。低曝光、增益 1× 的四相中位数均为 64 | 新 Bayer 顺序、方向、明暗场色彩、全分辨率成片 |
| 前摄桌面 | 旧版 libcamera 在 1300×980 RGB888 约 30 fps。GNOME Snapshot 48.0.1 通过 PipeWire 协商到 1920×1080 RGBA、30/1，记录到实际帧处理 | 新版首帧、前后切换、画面方向、文件保存及重新打开 |
| 后摄 S5K2P2 | 独立探针读出 2102:f001，73C2 SRAM CRC32 正确，启动签名 73c2:10b0。2664×1500 的帧计数 ff → 05 → 0d，5328×3000 为 ff → 03 → 07 | RAM 中完整 RAW10 帧、预览、16 MP 拍摄、AK7345 合焦、Rumba 防抖效果 |
| 色彩与调焦 | 新签名版 ARM64 SoftISP 通过实际 IPA 代理处理 2,386 帧合成 RAW10（前摄 1,074，后摄 1,312）。覆盖 6 种 RGB 排列、7 组实际尺寸、4 档亮度、50/60 Hz 频闪、两种光源、24 色块、反复停启和模拟对焦 | 灰卡、色卡、白炽灯和日光下的实拍偏差，镜头阴影及个体差异 |

**恢复优先。** 12 月 11 日 00:55 UTC 左右，首次后摄 DMA 实验期间 SSH 超时，随后 Wi-Fi、USB 网卡及串口均未恢复响应。旧探针曾一起操作 TOP05、CSIS0、FLITE0 和 SYSMMU。日志没有保留最后执行到的寄存器，故障点未确定。禁止原样重跑该探针。

02:09 UTC，主机仍显示旧 USB 节点，但实时读取设备描述符返回协议错误。只重置了这台手机的 USB 连接，设备未响应地址分配，主机在多次重试后报告 `error -71` 和 `unable to enumerate USB device`，详见第一轮 `usb-recovery.log`。临时 USB 网络配置已清理。

**05:45 UTC 这一轮的恢复线索。** 主机记录到 02:40:40 的 uniLoader 和 02:40:51 的 Linux USB 设备、串口及网卡，02:43:46 USB 再次断开。此后主机没有发现这台手机的 USB 设备，192.168.5.34 的邻居解析失败。USB 产品字符串不代表实际内核版本。仍需接回 USB 并保持供电，尽量避免再次重启，以便取回前次故障记录。本轮没有访问手机寄存器、启动取流或刷写 BOOT。原始时间线在 `camera-acceptance-20261211-0545/recovery-host.log`。

**10:52 UTC 这一轮。** 主机仍未发现手机 USB、串口或可用的 Wi-Fi 连接。没有取得新的 pstore、内核版本或实拍证据，未重跑 DMA 探针、写入手机或更换 BOOT。本轮依据历史日志复现了前摄换档后的曝光上限错误，在 ARM64 模拟中另行复现了后摄对水平条纹无法合焦。候选代码已通过相应的离线回归。设备恢复后，先取回旧日志，核对是否仍为 #15 内核和下列 BOOT 散列。保留其他内核更新和已有固件，不要自动转入取流。

12:29 UTC 经 USB SSH 恢复连接。原始 pstore 与实测保存在内核构建目录的 `camera-usb-20261211-1229/`。后摄独立探针通过两档传感器计数和停流检查，AK7345 回读 16、32、0，Rumba 伺服启停有正确应答。libcamera 同时枚举两路摄像头。`rear_check=1` 于访问下游前返回 `-EHOSTDOWN`，TOP05 为 `0x66262200`，CSIS0 和 BNS A 的 CAM_PLL 使能和锁定位均为 0。记录见 `trial-check1-a.log`。

15:57 UTC 这一轮的日志在 `camera-usb-20261211-1557/`。候选前摄在 RG10 下取到连续 RAW10 帧。签名版 libcamera 的 1300×980、1920×1080、2604×1960 分别收到 12、12、5 个有效 RGB 缓冲。1080p 最后三帧固定 2032 行，报告 32964 µs。手机上的 GNOME Snapshot 48.0.1 在独立 Xvfb 中协商成功，链路为 1920×1080 RGBA、全范围 sRGB。5.57 秒内接收器交付 125 帧、丢弃 44 帧。JPEG 重开成功，EXIF 方向为 8，按方向显示为 1080×1920，未嵌入 ICC。样片留在私有临时目录至试验结束。试验完成后恢复原模块和 PipeWire 配置。

16:20 UTC 批量补读摄像头时钟寄存器时设备失去响应。脚本未能返回首行，具体偏移未定位。主机随后记录 USB CDC 发送超时。用户重启后仍是 #15，BOOT 散列一致，pstore 中未增加本次故障记录。后续应通过驱动按电源、时钟、CSIS、FLITE 和 SYSMMU 分步核对，避免用 `/dev/mem` 批量读取摄像头时钟或下游寄存器。

设备恢复后先核对机型和内核，读取上次启动的证据，再安排分步试验。主机确认 `1209:9210`、`G9209UFSUSB` 和 CDC 网卡，核对 `192.168.42.2` 路由后，从 `192.168.42.1` 建立 USB SSH。项目根目录的 `tools/camera/recovery-status.sh` 支持原始 DEFLATE pstore 和 ECC 尾注，也会查 systemd-pstore 与最多六次启动日志。没有记录不能排除掉电、总线访问或内核异常。也可以在手机上分别执行以下命令。

```sh
tr -d '\000' </proc/device-tree/model
uname -a
cat /proc/sys/kernel/random/boot_id
ls -l /sys/fs/pstore /var/lib/systemd/pstore
journalctl -k -b -1 --no-pager | grep -Ei 'g9209-rear|CSIS|FLITE|sysmmu|SError|watchdog|stall|panic' | tail -80
grep -aEi 'g9209-rear|CSIS|FLITE|sysmmu|SError|watchdog|stall|panic' \
    /sys/fs/pstore/* /var/lib/systemd/pstore/* 2>/dev/null | tail -80
grep -E 'Cma(Total|Free)' /proc/meminfo
```

原 BOOT 的本地备份为 `backups/camera-20261210/boot-before-camera.img`，SHA-256 为 `fab56bd57a4b6cceada0f2f184d54f3ea244c50b0a1a1ea041bd7ed9686879c6`。前摄 BOOT 验收后设备曾更新至 #15，后一次核对的 BOOT SHA-256 为 `26cd30394a5d45a0d8b22d372eb25a285835ca2e37b013f58b89c0a0e6a35369`。不要用旧备份覆盖后续的 Wi-Fi 等改动。若还留有临时 `/lib/firmware/samsung/g9209-73c2-probe.bin`，先核对其散列、引用和加载状态，保留原厂具名文件。

## 驱动与固件

- [前摄基线](../../patches/camera/0001-g9209-front-camera.patch) 提供 PMIC、3 条 I²C 总线、MCLK、前摄和接收器。现有设备树空间有限，后摄候选驱动复用这些资源，不扩大 BOOT。
- [接收器增量](../../patches/camera/0002-g9209-rear-receiver.patch) 基于前摄基线，前后各注册一个媒体设备。CAM0 和 SYSMMU 共用，两个流互斥。后摄只读检查显示共用的 M4S4，禁止复位、清零或切换其时钟。候选驱动也不直接改写 TOP05。只有显式启用后摄 DMA 才创建后摄 IRQ 映射。诊断模式不注册该 IRQ。
- 已从原厂内核 `8951a1cb423dbc64d565ce1d9e632bae8007777a` 的 `top0_group2` 核对选钟。TOP05 的 CSIS0 和 BNS A 在旧日志中均选择父时钟 6，即 CAM_PLL。新驱动在访问下游寄存器前核查 TOP0 的 CAM_PLL 使能及锁定位、分频忙位、TREX 和四条 RXBYTE 门控。若返回 `-EHOSTDOWN`，先核对本次打印的时钟值。旧探针写过父时钟 2，不能据此定位当时卡死的环节。后摄设置 D-PHY 时保留无关位。
- [后摄 TOP0 时钟补丁](../../patches/camera/0003-g9209-rear-top0-clocks.patch) 接在 0001、0002 后。它在 CCF 注册 CSIS0 和 BNS A 的独立 mux、divider、gate。设备树把两者接到前摄已使用的 CC PLL，后摄两路均为 532 MHz。驱动先核对电源域与共享 PHY，再持有时钟，并在失败和停流时释放。阶段 1 只核对 TOP0。这个候选通过 ARM64 编译与接收器模拟，尚未上机。
- [板级驱动](g9209-camera-board.c) 按机型与总线路径匹配，检查 PMIC、供电电压、两个 24 MHz 时钟和硬件标识。后摄 I²C 地址为 0x2d，73C2 为 0x3d。先设置 0x0008=1、0x6428=8、0x642a=0，再经 SPI 向 0x00080000 传入 200112 字节的 EVT1 固件，每块最多 256 字节。芯片计算的 CRC32 应为 0x1c5e8d18。启动后以 0x003a=1 旁路，暂不启用未经验证的逐机校准。
- [S5K2P2 驱动](s5k2p2.c) 提供曝光、模拟增益、消隐、9 位绝对焦距控制和可选 OIS。诊断字符串中的 Rev. 3 对应 0xf0、固件选择器 **4**。旧的选择器 3 属于 0xc7，本机用它时帧计数停在 0xff。正确模式为 6 和 0，HTS 均为 5880，原厂 VTS 分别为 1586 和 3168。预览取流的候选配置额外将 VTS 设为 3172，目标约 30 fps。独立传感器测试保留原厂时序。
- 5328×3000 每张未压缩 RAW10 占 31,968,000 字节。全尺寸 SoftISP 和验收工具现用一个 RAW 输入缓冲与一个独立的丢帧缓冲，合计约 61 MiB，先前为 91.5 MiB。两个 RGB 输出使用 udmabuf。16 MP 模式以降低连续内存压力为先，转换期间会有意丢帧，不能按预览帧率验收。96 MiB CMA 仍可能因占用或碎片而不足。
- 后摄接收器挂在 I²C 适配器下，避免仅因探测接收器就唤醒传感器。固件上传和模式设定在 V4L2 `pre_streamon` 中完成，随后再次核对实际格式、供电、时钟和 PHY。只有通过这些检查才允许进入接收阶段。准备失败、FLITE 复位超时或遇到未知 SYSMMU 模式时中止后摄取流。
- 后摄旁路使用物理地址。如果平台设备已关联 IOMMU 组或存在未核实的 DMA 地址转换表，检查 4 和后摄取流均返回 `-EOPNOTSUPP`。VB2 输入缓冲与丢帧缓冲都要通过非零、16 字节对齐和完整跨度处于 32 位地址范围的检查。仅检查地址起点不能排除尾部跨越 4 GiB 的情况。此保护不能证明旧实验的失联原因。
- 显式后摄 DMA 路径在检查电源时钟、准备传感器、确认 SYSMMU 旁路、启用 IRQ 与取流、停流时记录阶段信息。实际排障还需独立的实时日志通道。VB2 的停流回调没有返回值，`g9209_last_stop_status` 保存上一次停流过程中首次出现的错误码。即使排空超时，也继续关闭 IRQ、停传感器、还原 SYSMMU 和下电。模拟测试覆盖正常关停、排空超时、复位失败、MMU 恢复失败、传感器关闭失败、复合失败和启动回退。

在项目根目录执行。输入目录应包含来自本机的 `fimc_is_fw2_2p2.bin` 和 `companion_fw_2p2_evt1.bin`，对应 SHA-256 为 `4acdec69c0aba561ad7d3d1c08d70b1411485903f81d9a639dad1a697293b26f` 和 `80196df3922dc337f25407bdfc4aa1688f410e404b20afb2e8255079e2e7726f`。

```bash
build=src/linux-7.4-rc5-g9209-camera-build
out=$(mktemp -d)
tools/camera/build-candidate.sh /path/to/stock-camera "$out/dual"
(cd "$out/dual/stage" && sha256sum --check SHA256SUMS)
python3 tools/camera/check-firmware.py "$out/dual/stage/lib/firmware/samsung"
```

脚本默认从已应用 0001 的 `src/g9209-inst` 复制两个源文件，在临时目录应用 0002。可用 `KERNEL_SRC`、`KERNEL_BUILD`、`CROSS_COMPILE` 指定源码、含匹配 `Module.symvers` 的构建树及工具链。驱动包包含三个模块、四个模式文件、73C2 固件及统计工具。脚本不会给手机安装文件或刷 BOOT。固件仅保存在本地包中。

构建时运行 [接收器模拟测试](../../tools/camera/test-receiver.sh)，用实际候选函数配合模拟寄存器和 VB2 队列，检查各步骤访问范围、超时回退、单缓冲回收、CSI 错误与合并中断。检测到非法槽位后，即使有迟到的帧结束中断，也必须把缓冲留到停流时再回收。模拟的 100 对中断中返回了 33 个应用帧，另有 67 帧进丢帧缓冲。此数据仅说明模拟的队列行为。

## 分步验收

先备份目标上的同名文件，检查模块版本、当前设备占用和板级服务。按日志逐项决定是否继续，保持串口或另一条可观测通道。出错就停止该步并还原。在确认方向和取流前不要将候选模块加入开机自动加载。

1. 用原前摄核对基础功能。将校验过的后摄固件放到固件搜索路径，单独装入 `g9209-rear.ko sensor_only=1`。检查两档计数增长和停流 0xff。该路径不注册接收器，不访问 CSIS、FLITE 或 SYSMMU。模块需要手动卸载。
2. 重新装入时增加 `test_lens=1` 可单独检查 Rumba 状态与 AK7345 的 16、32、0 位置回读。寄存器回读无法证明光学合焦。默认防抖关闭。
3. 使用同一包的 `s5k4e6.ko` 和 `exynos7420-cam.ko`。先装接收器，再装不带 `sensor_only` 的后摄模块。完整绑定时 V4L2 会持有传感器模块引用，重载前先关闭两路相机的客户端，卸载接收器以释放引用，再卸载后摄模块。不要强制卸载。接收器的只读模块参数 `rear_check` 在后摄绑定时执行一次，下表各项互相独立。
4. 核对每项结果、重启前日志以及屏幕稳定性后，才能考虑单独试验 `rear_dma=1`。其默认值为 0，禁止和非零 `rear_check` 合用。先验证预览，随后测试全分辨率。当前尚无后摄 DMA 成功记录。

对于步骤 1 和 2，先从主机用独立的 `packages.sha256` 核对压缩包，再在手机的私有临时目录解包。确认已取得历史故障记录后，在解包目录执行 `python3 bin/rear-sensor-check.py preflight`。这一步只读，校验机型、已加载的基线模块、包内文件及完整的 `uname -v`。本次目标为 `#15 SMP PREEMPT Thu Dec 10 15:33:09 GMT 2026`，该内核没有启用 CONFIG_MODVERSIONS。若版本不同，应先找到对应构建树并重建，保留设备上的更新。

预检后单独执行 `python3 bin/rear-sensor-check.py sensor`，查看新内核日志。两种模式的几何、HTS、VTS、四通道和初始化寄存器均应符合 F0 记录，计数要增长，停流读回 255，返回码为 0。确认屏幕和前摄正常后，才另行执行 `python3 bin/rear-sensor-check.py lens`。脚本在检查时占用空闲的前摄 VB2 队列，不采集前摄图像。固件同名文件有差异时停止。退出时卸载本次加载的模块，并仅删除本次新建且未被更换或修改的固件。

AK7345 斜坡移动结束后读取 9 位目标寄存器。Rumba 使能后等待 20 ms 回读，短传输、使能回读异常或写入应答丢失时尝试停机，未确认空闲时在断电前重试。镜头测试成功时还应看到 `Rumba servo disabled, idle confirmed`。镜头位置回读失败时仍尝试回到 0 并关闭伺服。参考原厂关断流程，关闭后每 10 ms 检查一次 0x0001，最多 20 次，读回 1 才确认空闲。模拟 I²C 已覆盖错误 ID、短传输、位置不符、超时和关断重试。CSI 包测试也会把传感器待机、73C2 停流或电源管理失败反馈给调用方。

| rear_check | 核查范围 |
| --- | --- |
| 0 | 只注册媒体设备，默认禁止后摄 STREAMON |
| 1 | 核对电源域、M4S4 和接收时钟门控。应用 0003 后只到 TOP0 |
| 2 | 在电源和时钟检查通过后读取 CSIS0 版本，预期 0x9000100d |
| 4 | 确认无 DMA 地址转换后只读空闲 FLITE0 和 SYSMMU 版本、控制及状态。预期版本 0x60020014，仅接受控制字 3 且已阻塞，或控制字 0 且已解除阻塞 |
| 3 | 启动 2664×1500 CSI 接收，轮询 VC0 帧起止并记录错误位。无 FLITE 和 SYSMMU 寄存器访问，不打开 DMA |

### 模式与曝光时序

旧 GNOME 日志在前摄切到 1920×1080 时仍显示曝光范围 4–1052 行。两档前摄的垂直消隐同为 80 行。V4L2 可跳过没有变化的消隐控制，导致预览档的曝光上限沿用到全尺寸读出。候选驱动在每次 ACTIVE 模式切换时显式刷新上限，TRY 不改变当前配置。后摄也检查切换前手动设置过相同消隐值的情况。模拟测试覆盖 64 次 ACTIVE 切换。实机应先用新模块复核以下值。

| 读出模式 | HTS | VTS | 像素时钟 | 曝光行数 | 计算帧周期 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 前摄 1304×980 | 5650 | 1060 | 180 MHz | 4–1052 | 33272 µs |
| 前摄 2608×1960 | 2920 | 2040 | 180 MHz | 4–2032 | 33093 µs |
| 后摄 2664×1500 | 5880 | 3172 | 560 MHz | 4–3164 | 33306 µs |
| 后摄 5328×3000 | 5880 | 3168 | 560 MHz | 4–3160 | 33264 µs |

用 `media-ctl -p` 或 sysfs 配对节点，避免假设后摄是固定编号。安装匹配的一组模块并确认两路客户端均已关闭后，用下列命令检查预览、全尺寸、再回到预览的变化。后摄只在常规绑定、`rear_dma=0`、`rear_check=0` 下先检查。工具占用一个 DMABUF 导入槽，临时修改 ACTIVE 格式并还原，不传入缓冲、不排队、不启动取流。驱动会话空闲时无需唤醒传感器。检查报错后先确认恢复成功，再处理该档时序。

```sh
bin/g9209-camera-check front timing /dev/videoN /dev/v4l-subdevN
bin/g9209-camera-check rear timing /dev/videoM /dev/v4l-subdevM
```

libcamera 按实际 HTS、VTS 和像素时钟换算行时间，在配置阶段拒绝错误的曝光上限。取流起始读取当前控制值，批量写入出错时读回已接受的值。FLITE 的单调时钟记录帧起始中断。暂按控制写完一个帧周期后的首个帧起始点生效，丢帧不会让控制记录错位。元数据中的 `ExposureTime`、`AnalogueGain` 和 `FrameDuration` 是控制值与时序的估算。实际生效延迟要用分档照明或快门阶跃实测。

### RAW10 取流

验收工具每档依次设置曝光 4 和 256、模拟增益 32，分别检查五帧，统计四个 Bayer 相位、报告丢帧并恢复原配置。不会把图像写入文件。全分辨率后摄的丢帧会单独报告，仍需检查输出，不能只依据退出码。新工具在停流后核对关停状态和计数，即使故障只影响丢帧缓冲也会报错。后摄缺少这些属性时拒绝启动。旧前摄基线仍可单独取 RAW。

末尾可加 `4` 或 `256` 限定只启动一次取流。工具在修改传感器前先申请视频队列，保留到传感器配置恢复后再释放。收到挂断、终止或中断信号时尝试停流并恢复设置。不能指望它在强制结束进程、断电或内核失去响应时完成清理。

```sh
g9209-camera-check front preview /dev/videoN /dev/v4l-subdevN
g9209-camera-check front full /dev/videoN /dev/v4l-subdevN
# 后摄 DMA 具备试验条件后再用 rear 替换 front。
```

### 隔离验证 libcamera 预览和拍照

在手机私有目录解包已核验的新版用户态压缩包，进入其中的 `opt/g9209-camera`。使用包内 [capture_check.py](../../tools/camera/capture_check.py)，无需覆盖已安装的库或修改 GNOME 服务。相机参数可以是 `cam -l` 的编号或完整 ID。示例假定前摄编号为 1。前摄要先装有正确旋转属性的候选传感器模块，旧驱动可能在属性核对时停止。

```sh
python3 bin/capture_check.py front preview 1
python3 bin/capture_check.py front preview 1 --frames 24
python3 bin/capture_check.py front 1080p 1 --frames 12 --exposure-us 32964 --gain 1
python3 bin/capture_check.py front full 1 --frames 5
python3 bin/capture_check.py front preview 1 --frames 24 --mains 50
python3 bin/capture_check.py front full 1 --frames 12 --exposure-us 10000 --gain 2 --wb 1.6 2.0
```

省略 `--frames` 只核对型号、位置、安装角度、控制项和输出格式。显式取流时按已核对的完整 ID 打开相机。后摄取流还须通过上面的硬件验收，脚本会检查驱动已开启 DMA 且不在诊断模式，不会改变模块参数。只在需要时以 2 到 120 帧做短测。

先跑前摄小尺寸预览，再跑 `front 1080p`。后者请求与旧 GNOME 日志相同的 1920×1080 取景尺寸，使用 BGR888 以便读取 PPM。应当从 2608×1960 输入裁切，最后三帧均为 2032 行、增益码 32。若仍为 1052 行，检查传感器驱动与时序，不能以调高增益代替。后摄的 `preview` 本身就是 1920×1080。

工具核对帧号、时间戳、带行对齐的字节数、黑电平、增益和矩阵。显式取流前后还核对接收器空闲、交付帧数和最近的停流状态。需保留同目录下的 `receiver_status.py`。每帧覆盖同一匿名 memfd 中的 PPM，最后核验文件头、尺寸和总长度，只输出统计及中心区域 RGB 分位数。写 PPM 会影响吞吐量。这里的帧率不能直接当作 GNOME 预览性能。最后仍须在 GNOME Snapshot 实测切换、横竖方向、保存及重新打开文件。

`--mains 50` 或 `--mains 60` 分别请求 10000 和 8333 µs 的照明周期。默认关闭防频闪。自动测光在光量允许时选择整数周期，再按整行量化并补偿增益。灯具采用高频 PWM、快门短于一个周期或手动固定曝光时要单独核对条纹。四种模式各用两种频率做了合成滚动快门测试，稳定后 12 帧的 RAW 亮度跨度从 30–57 个码值降到 0。只对这组理想输入成立。

`--ev` 允许自动曝光补偿 ±2 EV。手动成对指定快门和 1–16 倍增益时至少采集 8 帧，并核对最后 3 帧的量化值。手动白平衡使用红、蓝相对绿色的增益。直接使用 libcamera 时，曝光微秒数和模拟增益也可以分别固定，设为 0 清除对应固定值，`AeEnable` 控制是否继续自动测光。报告列出逐帧行数、增益码、白平衡和后摄对焦信息。

### GNOME 预览与 sRGB

可选的 [PipeWire 补丁](../../patches/camera/pipewire-1.4.2-g9209-srgb.patch) 适配 [Debian 的 PipeWire 1.4.2 源码](https://deb.debian.org/debian/pool/main/p/pipewire/pipewire_1.4.2.orig.tar.bz2)。仅为两颗传感器的六种 RGB 输出在候选及活动格式中声明全范围、RGB 矩阵、sRGB 曲线和 BT.709 原色。拒绝冲突的格式和协商后静默变化的布局。数组和只读元数据不再通过仅支持标量的属性接口下发。损坏或长度不符的帧交还数据循环回收。

普通 eventfd 会合并多个完成事件，旧回调每次只取一帧。插件为双摄 RGB 流启用信号量模式，暂停后清除旧队列，并保留仍由客户端持有的槽位。ARM64 测试对双缓冲和四缓冲各模拟 64 轮合并通知，共识别 256 个可交付帧和 128 个需要回收的错误帧。还需在 GNOME 连续切换、暂停和恢复时复测。

在目标机核对 Debian 13 arm64、PipeWire 1.4.2、系统 SPA 目录和已有服务环境，保留原有的自定义路径。先在私有目录验证两份用户态包，再将它们装入同一前缀。插件只增加 `/opt/g9209-camera/lib/spa-0.2/libcamera/libspa-libcamera.so` 及许可证。保留系统模块和 [原有库路径](../../rootfs/camera/50-g9209-libcamera.conf)。将 [可选配置](../../rootfs/camera/60-g9209-camera-srgb.conf) 用于 PipeWire 和 WirePlumber 的用户服务，默认回退到 `/usr/lib/aarch64-linux-gnu/spa-0.2`。如原来已设置 `SPA_PLUGIN_DIR`，先合并路径。重载用户服务配置并重启这两个服务会中断当前音视频会话。回滚时撤销本次增加的配置，恢复原环境和配套版本。

在手机上以桌面用户打开 Snapshot 并保持预览。下面的检查只读 PipeWire 图和接收器计数，不开启摄像头，不保存图像或完整会话图。每次切换稳定后单独检查对应方向。无插件时省略 `--require-srgb` 可检查基础链路。

```sh
python3 /opt/g9209-camera/bin/snapshot_check.py front --seconds 3 --require-srgb
python3 /opt/g9209-camera/bin/snapshot_check.py rear --seconds 3 --require-srgb
```

检查要求活动的 RGB 视频链路能唯一追溯到目标传感器，拒绝混合源、格式冲突、计数停滞、会话更换和接收错误。严格模式只认可摄像头端当前协商的色彩字段。`g9209_side` 和 `g9209_frame_counts` 位于对应的 `/sys/class/video4linux/videoN/` 下。同目录的 `g9209_last_stop_status` 在未发生停流或最近一次停流正常时为 0。计数依次为会话起始纳秒值、交付帧、正常丢弃帧、错误帧和失同步标志，停流后第一项为 0。接收帧率只能说明 RAW 缓冲交付，不能证明桌面每帧都完成渲染。

按 [Snapshot 48.0.1 源码](https://deb.debian.org/debian/pool/main/g/gnome-snapshot/gnome-snapshot_48.0.1.orig.tar.bz2) 和 PipeWire 的变换映射，前后摄期望的 GStreamer 标签分别为 `rotate-270`、`rotate-90`。前摄预览允许自拍镜像，后摄应显示为 back 且不镜像。用带文字、顶边箭头和红蓝色块的靶标核对横竖屏、切换后预览、保存文件和重新打开的效果。SPA 色彩声明不能证明 GStreamer 已将全部字段带入 caps，也不能证明 JPEG 带有 ICC。成片需另测。

主机进一步用 PipeWire 1.4.2 自带的 GStreamer 格式转换和方向映射代码读取 ARM64 插件测试输出的 Format 数据。六种 RGB 格式均由主机 GStreamer 1.28.9 按 sRGB 解释。测试将 ARM64 SoftISP 的四张合成色卡送入与 Snapshot 对应的 `decodebin3`、`wrappercamerabinsrc`、`camerabin` 和 `videoconvert`，在每组第一帧前发送方向标签。每种格式交替前后摄和 D65、A 光源，保存并重开共 24 张 JPEG。预览端收到正确的方向标签，成片前摄 EXIF 为 8、后摄为 6，均无镜像，未嵌入 ICC。色块中心往返误差与下表一致。这项测试由 appsrc 供图，预览接到 fakesink，未运行手机上的 GTK 界面或真实 PipeWire 会话。

## 色彩与对焦

[libcamera v0.4.0 补丁](../../patches/camera/libcamera-0.4.0-exynos7420.patch) 同时改动 libcamera、SoftISP 和 IPA 的共享结构。请成套构建和安装，保留匹配的 `.sign` 和调校 YAML。原厂 `libexynoscamera3.so` 的 SHA-256 为 `d4e72be72488f25f70b4947906358cc1564dbba30760db8e01962230ccfc4885`。

- 原厂 Camera3 静态元数据给出前摄 RGGB、后摄 GRBG，Android 顺时针角度为 270°、90°。V4L2 逆时针角度相应为 90°、270°。旁路、镜像和读出模式可能改变相位，应在各档用已知红蓝色块和方向标记复核。
- 前摄使用实测黑电平 64。后摄暂用同一值，待遮光测量。YAML 以 16 位数值 4096 表示。前摄现保留 10 位精度到 sRGB 查表，低光的 64、65、66 分别映射为 0、3、7。自动白平衡扣除黑电平并排除欠曝、过曝、明显偏色及跨越色块边界的样本。关闭 `AwbEnable` 可锁定白平衡或设置 `ColourGains`。输出 RGB 标为 sRGB，原始数据标为 RAW。
- 自动曝光在白平衡后的线性信号上以 18% 灰为目标，结合各 Bayer 单元最高通道的第 98 百分位保护高光。支持 `ExposureValue` ±2 EV 和 `AeEnable` 锁定。按请求保存对比度、曝光补偿、白平衡和对焦触发，保留 16 帧独立统计，防止后来的帧覆盖尚未处理的数据。用 `cam --metadata` 可核对每帧使用的黑电平、颜色增益、去除增益后的 3×3 矩阵及 AE/AWB 开关。实际快门时长、镜头屈光度仍需单独核验。
- 统计行号以输出裁剪区为原点。前摄 2608×1960 裁到 1920×1080 的合成回归测试中，原逻辑只统计了 76,800 个样本，修正后前后摄都得到 129,600 个。后摄 640×480 得到 19,200 个。去马赛克保留左右各两列边界，全尺寸 5328×3000 RAW 可输出 5324×3000 RGB。
- 后摄选取 S5K2P2 对应的 D65 与 A 光源矩阵，来自原厂 HAL 的 0x158cc0、0x158d08、0x158d50、0x158d98。将白平衡后的线性 RGB 经 D50 XYZ 转到 sRGB，按蓝红增益比的对数插值，再执行 sRGB 曲线。前摄原厂矩阵为单位矩阵。两者都需要日光和暖光下的实拍色卡，当前没有可报告的实测色差。
- 对焦从画面中央绿色像素的横向和纵向同相差分计算对比度，逐帧输出归一化的 `FocusFoM`，用粗扫和细扫选择 0–511 的 AK7345 位置。支持连续和单次触发，低照度和无纹理时保持或回退。连续模式在画面重新出现持续纹理后可再次合焦。当前没有镜头屈光度标定。
- 后摄元数据中的 `AfState` 为 0 空闲、1 扫描、2 算法判定合焦、3 失败。暗场单次扫描会超时。镜头移动后等待两帧，再核对延迟控制记录，最多另等四帧。写入未被接受时不会宣告成功。这个状态不能证明机构已经到位，需结合实拍清晰度与镜头回读。

### 后摄防抖对照

仅在前述分步验收、后摄短预览与可靠停流均通过后，才可在同一距离的固定靶上做单次对焦。示例假设 `cam -l` 中后摄编号为 2。使用防抖对照所需的曝光和增益，保持场景明亮、中心有清晰纹理。

```sh
python3 bin/capture_check.py rear preview 2 --frames 110 --af-once --exposure-us 2688 --gain 1
```

只向首帧发送一次触发。检查必须经历扫描、保持合焦至结束且最后三帧对比度得分有效。干净停流后，脚本核对唯一 S5K2P2 的设备号，以只读方式读取 `singleAF.cachedFocusCode`。该值是 V4L2 缓存的末次位置命令，关机停放后的实际位置可能不同。先在相同距离重复检查，结合实拍清晰度选择焦点码。工具不会启动防抖或改变驱动开关。

离线测试用 IPA 控制表代替相机对象，让 ARM64 版 `cam` 的原始 YAML 解析器读取检查脚本。单次对焦的两次 110 帧模拟均在序号 73 起保持合焦 37 帧，固定曝光 256 行、1 倍增益。两种条纹的目标码分别为 272、336。这些数值只用于模拟回归，不能代入实拍。

只有在镜头独立测试、后摄 DMA 预览和稳定停流都通过后，才能用 `bin/g9209-camera-check rear stability /dev/videoM /dev/v4l-subdevM 焦点码`。焦点码取 0–511，按测试距离实测选取。开始时要求防抖关闭。对准明亮、有二维细节的固定靶，固定对焦、曝光 256 行和 1× 增益，在同一次 2664×1500 取流中按关、开、开、关采集四段，共 164 帧。每段跳过 10 帧，随后测量 30 对相邻帧。程序尝试关停伺服并还原控制值，必须检查退出状态和驱动停流日志。

工具只输出中央绿色信号的位移统计。归一化相关峰经二维二次曲面插值，拒绝暗场、过曝、周期重复、边界峰、时序异常及丢帧。81 组已知合成位移的最大估计误差为 0.0335 像素。理想目标的位移设为关 2.5、开 0.6 像素时，测得 2.4841 和 0.5970 像素 RMS。该结果只验证估算算法。实测需固定靶距、光照和可重复的振动输入，重复多轮并核对清晰度。手持晃动和伺服使能位均不足以证明防抖效果。

### 逐帧调校与停启

直接调用 IPA 时，原先的测试没有覆盖实际代理队列。改用签名模块和 `IPAProxySoft` 后，重现了当前帧沿用旧白平衡参数的问题，失败记录见上一轮 `camera-acceptance-20261211-0545/proxy-before.log`。新版将请求、统计和参数计算串行放在管线线程，去马赛克留在工作线程。每帧的 RGB 处理和元数据使用同一份参数。停流时先等待已排队的处理结束，再释放缓冲。重新启动会清除手动设置及旧的传感器控制记录。

ARM64 回归中，两个传感器各重复启停 4 轮，每轮连续提交 4 帧交替红蓝增益请求，再一次性交付回调，核对顺序、通道值和缓冲回收。另将测试用黑电平设为 67，验证 YAML 的 4288 不会截成 4096，曝光统计、白平衡、曲线和元数据都保留 RAW10 精度。实机调校文件仍使用 4096。

### 用实拍色块核对原厂数据

每颗摄像头的每档读出模式单独测量。保持光源、距离和曝光一致，先遮光，再用哑光灰卡、红色块和蓝色块依次覆盖画面中心。分别把 `g9209-camera-check` 的标准输出存为 `dark.log`、`gray.log`、`red.log`、`blue.log`。工具只输出数值，JSON 行记录中心 128×128 区域在四个 Bayer 相位的 p10、p50、p90。

```bash
python3 tools/camera/calibrate.py matrices /path/to/libexynoscamera3.so
python3 tools/camera/calibrate.py patches dark.log gray.log red.log blue.log
```

第一条命令从匹配哈希的原厂库复算色彩矩阵。第二条命令默认选择曝光 256，可用 `--exposure 4` 分析短曝光。以灰卡各相减去暗场后的值归一化红蓝响应，辨认 Bayer 顺序并估算白平衡增益。退出码 2 表示实测排列与驱动声明不一致，退出码 1 表示样本不足或配置不一致。输出只供复核，不会改写设备和调校文件。四个色块不足以替代多色卡的色差测量。

### 镜头暗角和边角色偏

先确认 Bayer 排列。每档单独在固定曝光和增益下采一份遮光、一份均匀漫射白板，再将手机在镜头轴线上旋转 180° 采第二份白板。白板应填满画幅，避开纹理、热点、阴影和频闪。只在明确指定 `flat` 时才记录 9×7 个 48×48 区域的四相分位数。每份使用不同文件，确认采集与还原成功。

```sh
bin/g9209-camera-check front preview /dev/videoN /dev/v4l-subdevN 256 flat > dark-grid.log
# 移除遮光物并对准白板
bin/g9209-camera-check front preview /dev/videoN /dev/v4l-subdevN 256 flat > white-grid.log
# 将手机绕光轴旋转 180°
bin/g9209-camera-check front preview /dev/videoN /dev/v4l-subdevN 256 flat > rotated-grid.log
python3 tools/camera/calibrate.py flat dark-grid.log white-grid.log rotated-grid.log
```

分析按传感器坐标逐格扣除黑电平，对两个方向的中心归一化响应取几何平均，输出绿色相对中心的 EV 和红蓝相对绿色的偏差。不旋转网格数据。两次照明的中心差超过 0.25 EV 或空间响应差超过 0.18 EV 时拒绝该组。四档模拟数据中，已知角落绿色衰减 1 EV、最大通道偏差 0.25 EV，测得 −1.00054 EV 与 0.25183 EV。`relativePhaseGains` 仅供分析，未写入 ISP。对称的照明不均仍可能被误判成镜头暗角。

### 成片色差与方向

主机的 [measure_chart.py](../../tools/camera/measure_chart.py) 可读取 `cam` 写出的 BGR888 PPM 或 GNOME Snapshot 保存的 RGB JPEG。需要 NumPy、Pillow 和 LittleCMS 2。按 EXIF 方向读图，优先使用嵌入的 ICC 配置，未带配置的照片按 sRGB 解释并在报告中注明。脚本只输出数值。

实测时使用与实体色卡、光源和参考白点匹配的数据。参考 JSON 需要 `rows`、`columns`、`space` 和 `patches`。每块按标准方向逐行录入唯一名称与三个通道值。`space` 取 `Lab-D50` 或 `sRGB`，后者是 0 到 255。下面的四块示例只说明格式，不适合作为实拍标准。

```json
{"rows":2,"columns":2,"space":"sRGB","patches":[
  ["red",196,42,40],["green",54,149,72],["blue",42,47,159],["grey",118,118,118]
]}
```

在 EXIF 校正后的照片上，按左上、右上、右下、左下顺序给出色块网格外沿的四个角，排除边框。省略坐标表示网格填满整张图。

```bash
python3 tools/camera/measure_chart.py photo.jpg reference.json \
  --corners 125 80 1105 94 1110 750 120 742
```

脚本采样每块中央 40% 的区域，在八种旋转和镜像排列中按平均 ΔE00 选出最匹配的方向。检查 `referenceCornersInPhoto`、`mirrored` 和 `ambiguousOrientation`。若最优与次优平均色差相差不到 1，方向判断需人工核对。逐块检查截幅比例、亮度和色度误差、p90 与 p10 差值。色卡曝光不均、反光或参考不匹配时，不宜据此修改矩阵。

### 前摄矩阵实测

先用默认单位矩阵，锁定曝光、增益和白平衡。拍摄两帧同一张实体色卡，匹配测量光源。显式使用 `capture_check.py ... --chart-ppm 新文件.ppm` 才保留最后一帧，文件权限为 0600。运行 `python3 tools/camera/fit_front_colour.py train.ppm verify.ppm reference.json`，需要时为两张图各指定四角坐标。拟合留出三分之一的彩色色块验算，并使每行系数和为 1，保持中性阶。

拿到实测结果后，在私有前摄 `s5k4e6.yaml` 的 `Lut` 下添加 `s5k4e6Matrix`，用 `capture_check.py front preview 1 --frames 12 --expect-front-ccm fit.json` 核对量化后的矩阵，再拍独立样张。若已用实测修改黑电平，另加 `--expect-black`。RAW 检查工具支持所选模式允许的整数曝光行数，做四块和均匀场对照时须保持行数一致。在合成测试中，第三组色块经签名 ARM64 IPA 后平均 ΔE00 从 4.571 降至 0.152。当前仍需要该台手机的实拍结果。

### 复现软件测试

可以直接用 [构建脚本](../../tools/camera/build-libcamera.sh) 从 libcamera v0.4.0 原始压缩包开始。脚本在新目录中应用补丁、签名、验签并运行回归测试，只打包安装树。不要分发 Meson 构建目录内的 IPA 私钥。

本机已保存本轮使用的交叉编译输入。项目路径变化后要同步修正 `trixie-arm64.ini` 中的绝对路径。GCC 16 交叉工具链配合 Debian 13 的 GCC 14 头文件时，针对标准库共享指针的推测去虚拟化会产生数组边界警告。该交叉文件关闭了这项优化，保留 `-Werror`。以下命令在项目根目录执行。

```bash
inputs="$PWD/src/linux-7.4-rc5-g9209-camera-build/camera-build-inputs"
out=$(mktemp -d)
python3 tools/camera/calibrate.py matrices /path/to/stock-camera/libexynoscamera3.so > "$out/matrices.json"
CAMERA_CHART_MATRICES="$out/matrices.json" \
PYTHONPATH="$inputs" LIBEVENT_DIR="$inputs/trixie-sysroot/usr/lib/aarch64-linux-gnu" \
  tools/camera/build-libcamera.sh "$inputs/libcamera-v0.4.0.tar.gz" \
    "$out/colour" "$inputs/trixie-arm64.ini"
python3 tools/camera/build-spa.py "$inputs/pipewire_1.4.2.orig.tar.bz2" \
    "$out/colour/stage/opt/g9209-camera" "$out/spa" --cross-file "$inputs/trixie-arm64.ini"
```

最后一步只编译独立 SPA 插件，要求原始 PipeWire 压缩包的 SHA-256 为 `aa9098001e1bc2f7742140727e19bcd57812b686840923afda2be6c227b88bf0`。测试在 QEMU 中加载实际的三个 SPA 工厂，并用同源 C++ 代码检查六种内存排列、色彩字段、方向、坏帧、合并事件和暂停时的槽位归属。

在主机复测 JPEG 时，另需 GStreamer 的开发头、PyGObject、Python GI 绑定、GStreamer Base/Good/Bad 插件、摄像头封装及 JPEG 元素。下列命令只读本机构建目录，使用临时合成图，不访问实际相机。

```bash
python3 -B tools/camera/test-libcamera.py "$out/colour/src" "$out/colour/build" \
    "$out/colour/stage/opt/g9209-camera" --cross-file "$inputs/trixie-arm64.ini" \
    --chart-matrices "$out/matrices.json" --desktop-spa "$out/spa"
```

也可在 Debian 13 arm64 环境准备 libcamera v0.4.0 源码和构建依赖，确保有 OpenSSL、libcrypto 或 GnuTLS、libevent、Meson 和 Ninja。手动构建时使用干净的源码目录。

```bash
src=/path/to/libcamera-v0.4.0
out=$(mktemp -d)
patch --batch --fuzz=0 -d "$src" -p1 < patches/camera/libcamera-0.4.0-exynos7420.patch
meson setup "$out/build" "$src" --buildtype=release --prefix=/opt/g9209-camera --libdir=lib \
    -Dpipelines=simple,uvcvideo -Dipas=simple -Dcam=enabled
ninja -C "$out/build"
DESTDIR="$out/stage" meson install -C "$out/build"
python3 tools/camera/test-libcamera.py "$src" "$out/build" "$out/stage/opt/g9209-camera"
```

交叉构建时在 Meson setup 和测试脚本中都加 `--cross-file /path/to/trixie-arm64.ini`。测试脚本支持使用字面量定义 `cpp`、`sys_root`、`cpp_args`、`cpp_link_args` 的 AArch64 文件。先在宿主验证两个算法测试，再以 QEMU 执行打包后的 IPA 和去马赛克代码。模拟用 memfd 代替 DMA-BUF，`DMA_BUF_IOCTL_SYNC` 预期返回 ENOTTY。真机缓存一致性需另测。

传入 `CAMERA_CHART_MATRICES` 时额外运行四组 24 色块成片测试。也可以为 `test-libcamera.py` 添加 `--chart-matrices /path/to/matrices.json`。测试通过原厂矩阵的逆变换合成 RGGB 和 GRBG，运行实际 ARM64 软件 ISP 和 `cam` 的 PPM 写出代码，再对成片计算 ΔE00。前摄使用与后摄相同的模拟光源增益，前摄矩阵为单位阵。另测 JPEG、ICC、EXIF、八种方位、模糊方向和非法网格。

## 本机产物

本轮候选位于 `src/linux-7.4-rc5-g9209-camera-build/camera-acceptance-20261211-1052/`。在该目录运行 `sha256sum -c packages.sha256` 和 `sha256sum -c evidence.sha256`，从仓库根目录用 `sha256sum -c 路径/sources.sha256` 复核源码。三个候选包可解到同一个空目录，分别核对 `driver-files.sha256`、`libcamera-files.sha256` 和 `spa-files.sha256`。此前各轮目录与前摄基线包均已保留。新旧版的代理接口和共享内存结构不同，切勿混用 IPA、libcamera 或调校文件。

| 文件 | 内容 |
| --- | --- |
| `g9209-dual-camera-candidate.tar.zst` | 后摄板级与传感器、双摄接收器、前摄模块、固件和验证工具 |
| `g9209-libcamera-0.4.0-colour-arm64.tar.zst` | ARM64 libcamera、签名 IPA、两个调校文件、cam、逐帧检查和桌面链路检查工具 |
| `g9209-pipewire-1.4.2-srgb-arm64.tar.zst` | 可选的摄像头 SPA 插件及许可证 |
| `camera-sources.tar.zst` | 本轮驱动、补丁、测试、说明与相关服务配置，不含固件或密钥 |
| `driver-build.log`、`receiver-unit.log`、`ipa.log` | 模块构建、模拟寄存器和 ARM64 回归结果 |
| `recovery-host.log` | 本轮主机的 USB、串口和 Wi-Fi 连接检查 |
| `libcamera-sign-public.pem`、`*-files.sha256` | IPA 验签公钥及解包文件散列 |
| `exposure-before.log`、`af-before.log` | 旧版前摄换档与 ARM64 模拟后摄失焦记录 |
| `offline-tests.log`、`ipa-recheck.log` | 主机 ASan 和 UBSan 检查、ARM64 模拟采集、逐帧回调及色彩回归 |
| `spa-build.log`、`verification.log` | 复建插件两个目录所得归档完全相同，另有三个包的解包复验 |
| `desktop-jpeg.log` | ARM64 合成色卡经过主机 GStreamer 拍照与 JPEG 重开的 24 组数据 |
| `inputs.sha256` | 在相邻的 `camera-build-inputs` 目录复核输入文件 |

四档模拟亮度下的闭环测光最终灰阶为 116–120，最后 10 帧各档均无跳变。模拟日光和暖光下，灰卡位于大片红色背景中时两路中央均为 RGB (119,119,119)。竖纹和横纹目标的模拟峰位分别为 272 和 336，均准确返回，各用 17 条位置指令。所有 512 个理想峰位都通过了算法测试。

| 软件往返测试 | 平均 ΔE00 | 最大 ΔE00 |
| --- | ---: | ---: |
| 前摄 D65 | 0.124 | 2.020 |
| 前摄 A | 0.175 | 2.451 |
| 后摄 D65 | 0.200 | 1.664 |
| 后摄 A | 0.330 | 2.810 |

这些数值只量化已知输入经软件处理后的误差，不能代表手机实际拍摄色差。前摄黑电平实测和后摄独立计数等历史记录仍在 `../camera-acceptance-20261211/`。
