#!/bin/bash
# G9209 BCM4358 UART 蓝牙初始化（适配 Linux 7.4 + Debian 13 libgpiod v2）
#
# 说明：
#   - Linux 7.4 已启用 CMU_TOPC（fout_aud_pll ~202.6 MHz → sclk_uart ~50.65 MHz 真实频率）
#     且 reset_exynos7420_lpass 已开启 LPASS_INTR_CPU_MASK BIT(1)，无需 6.6 时代的
#     g9209_bt_transport 模块（且不能把 mout_aud_pll_user 切回 fin_pll，否则影响音频）。
#   - Debian 13 升级至 libgpiod v2.2.1，gpioset 改用 `-c <chip> <line>=<val>`（默认常驻持有）。
set -u

ADDR=$(python3 -c "import json;print(json.load(open('/etc/g9209-bluetooth.conf'))['factory_address'].upper())" 2>/dev/null || echo "")
log() { echo "G9209-BT: $*"; }

# 动态按 label 查找 GPIO chip（BT_EN=gpf4-1, BT_WAKE=gpr3-4）
find_chip() {
    local label="$1" fallback="$2" chip
    chip=$(gpiodetect 2>/dev/null | awk -v l="[$label]" '$2 == l {print $1; exit}')
    echo "${chip:-$fallback}"
}

BT_EN_CHIP=$(find_chip gpf4 gpiochip32)
BT_WAKE_CHIP=$(find_chip gpr3 gpiochip27)
GPIOSET_VER=$(gpioset --version 2>&1 | head -n1 || true)
IS_GPIOD_V2=0
case "$GPIOSET_VER" in
    *" v2."*|"gpioset (libgpiod) v2"*) IS_GPIOD_V2=1 ;;
esac

BT_PID=""
WAKE_PID=""
EN_PID=""
cleanup() {
    kill ${BT_PID:-} ${EN_PID:-} ${WAKE_PID:-} 2>/dev/null || true
}
trap cleanup EXIT TERM INT

# 1) 清理残留
pkill -x btattach 2>/dev/null || true
pkill -f "gpioset.*(${BT_EN_CHIP}|${BT_WAKE_CHIP})" 2>/dev/null || true
sleep 1
# 等 hci0 消失
for _ in $(seq 1 20); do [ -e /sys/class/bluetooth/hci0 ] || break; sleep 0.25; done
log "clean state: hci=$(ls /sys/class/bluetooth/ 2>/dev/null | tr '\n' ' ') chips=${BT_EN_CHIP}(gpf4)/${BT_WAKE_CHIP}(gpr3) gpiod_v2=${IS_GPIOD_V2}"

# 2) BT_EN 拉低 2 秒硬复位
if [ "$IS_GPIOD_V2" = "1" ]; then
    timeout 2 gpioset -c "$BT_EN_CHIP" 1=0 >/dev/null 2>&1 || true
else
    gpioset --mode=time --sec=2 "$BT_EN_CHIP" 1=0 || log "BT_EN low failed"
fi
sleep 0.2

# 3) 兼容旧 6.6 内核：仅当模块存在且尚未加载时才按需加载
if modinfo g9209_bt_transport >/dev/null 2>&1; then
    modprobe g9209_bt_transport || log "WARNING: g9209_bt_transport load failed"
    sleep 0.5
fi

# 4) BT_WAKE=1, BT_EN=1（常驻持有）
if [ "$IS_GPIOD_V2" = "1" ]; then
    gpioset -c "$BT_WAKE_CHIP" 4=1 >/dev/null 2>&1 &
    WAKE_PID=$!
    sleep 0.3
    gpioset -c "$BT_EN_CHIP" 1=1 >/dev/null 2>&1 &
    EN_PID=$!
else
    gpioset --mode=signal "$BT_WAKE_CHIP" 4=1 &
    WAKE_PID=$!
    sleep 0.3
    gpioset --mode=signal "$BT_EN_CHIP" 1=1 &
    EN_PID=$!
fi
sleep 0.5
log "BT_EN=$(grep -A1 "${BT_EN_CHIP}:" /sys/kernel/debug/gpio 2>/dev/null | tail -n1 | tr -s ' ')"

# 5) 挂接 HCI
BASE=$(dmesg | grep -c "BCM4358A3 Samsung Zero EU" || true)
btattach -B /dev/ttySAC0 -P bcm -S 115200 &
BT_PID=$!

# 6) 等固件下载完成（以 dmesg 计数增长为准）
ready=0
for _ in $(seq 1 120); do
    NOW=$(dmesg | grep -c "BCM4358A3 Samsung Zero EU" || true)
    if [ "${NOW:-0}" -gt "${BASE:-0}" ]; then
        ready=1
        break
    fi
    if ! kill -0 "$BT_PID" 2>/dev/null; then
        log "btattach exited early"
        exit 1
    fi
    sleep 0.5
done
if [ "$ready" != 1 ]; then
    log "firmware init timeout"
    exit 1
fi
log "firmware loaded"

# 6b) 固件就绪后等控制器收尾（避免 Busy/Rejected）
sleep 3

# 7) 恢复出厂蓝牙地址：power off → public-addr → power on
if [ -n "$ADDR" ]; then
    set_addr_ok=0
    for attempt in $(seq 1 5); do
        off_ok=0
        for _ in $(seq 1 40); do
            btmgmt -i 0 power off >/dev/null 2>&1 || true
            S=$(btmgmt -i 0 info 2>/dev/null | grep "current settings" || true)
            case "$S" in
                *powered*) sleep 0.5 ;;
                *) off_ok=1; break ;;
            esac
        done
        if [ "$off_ok" != 1 ]; then
            log "attempt $attempt: controller still powered"
            sleep 2
            continue
        fi
        OUT=$(btmgmt -i 0 public-addr "$ADDR" 2>&1)
        RC=$?
        if [ "$RC" = 0 ] && ! echo "$OUT" | grep -q "failed"; then
            log "attempt $attempt: address set OK ($ADDR)"
            set_addr_ok=1
            break
        fi
        log "attempt $attempt: public-addr rc=$RC out=$(echo "$OUT" | tr -d '\r\n' | sed 's/\x1b\[[0-9;]*m//g' | head -c 100)"
        sleep 2
    done
    if [ "$set_addr_ok" != 1 ]; then
        log "WARNING: factory address not restored"
    fi
fi

sleep 1
btmgmt -i 0 power on >/dev/null 2>&1 || true
hciconfig hci0 up >/dev/null 2>&1 || true
sleep 1
log "done: $(btmgmt -i 0 info 2>/dev/null | grep -E 'addr |current settings' | tr '\n' ' ' | tr -s ' ')"
log "hci0 ready"

# 保持前台（守护子进程）
wait "$BT_PID"
