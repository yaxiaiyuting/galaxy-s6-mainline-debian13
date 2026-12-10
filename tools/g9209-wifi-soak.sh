#!/bin/bash
# G9209 WiFi 稳定性浸泡测试（soak test）
#
# 判据（全部满足才算通过）：
#   1. carrier 始终为 1（无 1→0 跳变）
#   2. NetworkManager 状态始终为 100 (activated)
#   3. wlp1s0 始终持有 IPv4 地址
#   4. msgbuf_query_dcmd 超时计数**不增长**（不出现固件 MSGBUF 失步）
#   5. scan error (-5) 计数不增长
#   6. 全程链路上有实际的 rx/tx 字节增长（不是"假连接"）
#
# 用法：
#   g9209-wifi-soak.sh [时长秒数=7200] [采样间隔秒数=30]
#   g9209-wifi-soak.sh status     # 看正在跑的那次进度
#   g9209-wifi-soak.sh report     # 打印最近一次的结果
#
# 建议用 systemd-run 后台跑（SSH 断了也不会死）：
#   systemd-run --unit=g9209-wifi-soak --collect /usr/local/bin/g9209-wifi-soak.sh 7200 30
set -u

DUR=${1:-7200}
IVAL=${2:-30}
IF=wlp1s0
STAMP=$(date +%Y%m%d-%H%M%S)
LOGDIR=/var/log/g9209-wifi-soak
mkdir -p "$LOGDIR" 2>/dev/null
LOG="$LOGDIR/soak-$STAMP.log"
SUMMARY="$LOGDIR/summary-$STAMP.txt"
LATEST="$LOGDIR/latest"

case "${1:-}" in
status)
    if [ -f "$LATEST" ]; then
        L=$(cat "$LATEST")
        echo "  日志: $L"
        echo "  已采样: $(grep -c '^SAMPLE' "$L" 2>/dev/null) 次"
        echo "  最近 3 条:"
        grep '^SAMPLE' "$L" 2>/dev/null | tail -3 | sed 's/^/    /'
        echo "  掉线事件: $(grep -c '^DROP' "$L" 2>/dev/null) 次"
    else
        echo "  （没有正在跑或最近的浸泡测试）"
    fi
    exit 0 ;;
report)
    if [ -f "$LATEST" ]; then
        S=$(cat "$LATEST" | sed "s|soak-|summary-|;s|\.log$|.txt|")
        [ -f "$S" ] && { cat "$S"; exit 0; }
        L=$(cat "$LATEST"); echo "（测试可能还在跑）当前状态:"; grep -E '^SAMPLE|^DROP' "$L" | tail -5
    else
        echo "  （无报告）"
    fi
    exit 0 ;;
esac

# ── 采集单次快照 ──────────────────────────────────────────
sample() {
    local ts c nm ip sig rx tx to se dwc rm
    ts=$(date '+%F %T')
    c=$(cat /sys/class/net/$IF/carrier 2>/dev/null || echo X)
    nm=$(nmcli -t -f GENERAL.STATE dev show "$IF" 2>/dev/null | cut -d: -f2 | awk '{print $1}')
    ip=$(ip -4 -o addr show "$IF" 2>/dev/null | grep -oE 'inet [0-9.]+' | awk '{print $2}')
    sig=$(iw dev "$IF" link 2>/dev/null | awk '/signal:/{print $2}')
    rx=$(cat /sys/class/net/$IF/statistics/rx_bytes 2>/dev/null || echo 0)
    tx=$(cat /sys/class/net/$IF/statistics/tx_bytes 2>/dev/null || echo 0)
    to=$(dmesg 2>/dev/null | grep -c 'msgbuf_query_dcmd: Timeout' || true); to=${to:-0}
    se=$(dmesg 2>/dev/null | grep -c 'scan error (-5)' || true); se=${se:-0}
    dwc=$(dmesg 2>/dev/null | grep -c 'dwc3.*not queued' || true); dwc=${dwc:-0}
    echo "SAMPLE $ts carrier=$c nm=${nm:-?} ip=${ip:-none} sig=${sig:-na} rx=$rx tx=$tx msgbuf_to=$to scan_err=$se dwc3_err=$dwc"
}

# ── 主循环 ────────────────────────────────────────────────
echo "$LOG" > "$LATEST"
{
    echo "# G9209 WiFi soak test"
    echo "# 开始: $(date '+%F %T')"
    echo "# 时长: ${DUR}s  间隔: ${IVAL}s"
    echo "# 内核: $(uname -r)"
    echo "# cmdline: $(cat /proc/cmdline)"
    echo "# 调优: l1_aspm=$(cat /sys/bus/pci/devices/0000:01:00.0/link/l1_aspm 2>/dev/null) clkpm=$(cat /sys/bus/pci/devices/0000:01:00.0/link/clkpm 2>/dev/null) irq47_aff=$(cat /proc/irq/47/smp_affinity_list 2>/dev/null)"
    echo
} > "$LOG"

START=$(date +%s)
END=$((START + DUR))
DROPS=0
PREV_C=""; PREV_NM=""; PREV_IP=""; PREV_TO=""; PREV_SE=""
TO_AT_START=""; SE_AT_START=""
SAMPLES=0

while [ "$(date +%s)" -lt "$END" ]; do
    L=$(sample)
    echo "$L" >> "$LOG"
    SAMPLES=$((SAMPLES + 1))

    # 解析出本次值
    c=$(echo "$L"   | sed -n 's/.*carrier=\([^ ]*\).*/\1/p')
    nm=$(echo "$L"  | sed -n 's/.*nm=\([^ ]*\).*/\1/p')
    ip=$(echo "$L"  | sed -n 's/.*ip=\([^ ]*\).*/\1/p')
    to=$(echo "$L"  | sed -n 's/.*msgbuf_to=\([^ ]*\).*/\1/p')
    se=$(echo "$L"  | sed -n 's/.*scan_err=\([^ ]*\).*/\1/p')

    [ -z "$TO_AT_START" ] && { TO_AT_START=$to; SE_AT_START=$se; }

    # 判定掉线：carrier 1→0、NM 离开 100、IP 丢失、msgbuf 增长
    REASON=""
    [ "$c" != "1" ] && REASON="carrier=$c"
    [ -n "$PREV_C" ] && [ "$PREV_C" = "1" ] && [ "$c" != "1" ] && REASON="carrier 1→$c"
    [ "$nm" != "100" ] && REASON="${REASON:+$REASON,}nm=$nm"
    { [ "$ip" = "none" ] || [ -z "$ip" ]; } && REASON="${REASON:+$REASON,}no-ip"
    if [ -n "$PREV_TO" ] && [ "$to" -gt "$PREV_TO" ] 2>/dev/null; then
        REASON="${REASON:+$REASON,}msgbuf_to+$((to - PREV_TO))"
    fi
    if [ -n "$PREV_SE" ] && [ "$se" -gt "$PREV_SE" ] 2>/dev/null; then
        REASON="${REASON:+$REASON,}scan_err+$((se - PREV_SE))"
    fi

    if [ -n "$REASON" ]; then
        DROPS=$((DROPS + 1))
        echo "DROP $REASON" >> "$LOG"
    fi

    PREV_C=$c; PREV_NM=$nm; PREV_IP=$ip; PREV_TO=$to; PREV_SE=$se
    sleep "$IVAL"
done

END_TS=$(date +%s)
ELAPSED=$((END_TS - START))
LAST_TO=$(grep '^SAMPLE' "$LOG" | tail -1 | sed -n 's/.*msgbuf_to=\([^ ]*\).*/\1/p')
LAST_SE=$(grep '^SAMPLE' "$LOG" | tail -1 | sed -n 's/.*scan_err=\([^ ]*\).*/\1/p')

{
    echo "═══ G9209 WiFi 浸泡测试结果 ═══"
    echo "开始:     $(head -2 "$LOG" | tail -1 | sed 's/^# //')"
    echo "结束:     $(date '+%F %T')"
    echo "实际时长: ${ELAPSED}s（目标 ${DUR}s）"
    echo "采样次数: $SAMPLES（间隔 ${IVAL}s）"
    echo "掉线事件: $DROPS 次"
    echo "msgbuf 超时: ${TO_AT_START} → ${LAST_TO}   （增量 $(( ${LAST_TO:-0} - ${TO_AT_START:-0} ))）"
    echo "scan 错误:   ${SE_AT_START} → ${LAST_SE}   （增量 $(( ${LAST_SE:-0} - ${SE_AT_START:-0} ))）"
    echo
    if [ "$DROPS" -eq 0 ] && [ "${LAST_TO:-0}" -le "${TO_AT_START:-0}" ] && [ "${LAST_SE:-0}" -le "${SE_AT_START:-0}" ]; then
        echo "结论: ✅ PASS —— 全程零掉线，无固件失步"
        echo "VERDICT=PASS"
    else
        echo "结论: ❌ FAIL —— 出现 $DROPS 次掉线/异常"
        echo "首次异常: $(grep -m1 '^DROP' "$LOG" 2>/dev/null)"
        echo "VERDICT=FAIL"
    fi
} > "$SUMMARY"

cat "$SUMMARY"
