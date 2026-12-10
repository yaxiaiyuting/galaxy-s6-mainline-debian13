#!/bin/bash
# G9209 WiFi 看门狗 v4
#
# v3 的两个致命缺陷（2026-12-10 实测确认）：
#
#   缺陷 1：用 carrier 当健康判据
#     B 型故障（固件 MSGBUF 失步）时 carrier 仍然是 1 —— 链路层关联着，
#     但固件不回应任何 dcmd，扫描/握手全失败。v3 的 line 37
#     `if [ "$CARRIER" = "1" ]; then exit 0` 直接早退，
#     后面的 RECOVER-B 分支**从未执行过**（日志里一次都没有）。
#
#   缺陷 2：unbind/bind 不是本机 B 型的可用恢复手段，反而会恶化
#     实测：echo 0000:01:00.0 > .../brcmfmac/unbind 成功，接口消失；
#     随后 bind 报
#       "brcmfmac 0000:01:00.0: Unable to change power state from
#        D3cold to D0, device inaccessible"
#     设备再也回不来（power_state 卡在 D3cold）。
#     ⇒ 本机 B 型的唯一可靠恢复是**重启整机**。
#
# v4 原则：
#   1. 健康判据 = carrier + NM 已连接 + 有 IPv4 + msgbuf/scan 错误都没有新增
#      （不看 carrier 单项；NM 假健康时也能靠错误计数增长抓住）
#   2. 绝不做 unbind/bind
#   3. B 型：先温和 nudge（nmcli up），N 次仍不行 → 报警"需要重启"
#   4. A 型（D3cold / No clock / 设备丢失）→ 只报警
set -u

DEV=0000:01:00.0
IF=wlp1s0
CON=CMCC-YKPt-5G
ST=/run/wifi-recover.state
TOF=/run/wifi-recover.to
SEF=/run/wifi-recover.scanerr
LOG=/var/log/wifi-recover.log


# grep -c 在无匹配时输出 "0" 且 exit 1，所以不能写 `|| echo 0`（会拼出两行）。
# 统一走这个函数，并强制成纯数字。
cnt() { dmesg 2>/dev/null | grep -c -- "$1" || true; }
num() { local v; v=$(printf '%s' "${1:-0}" | tr -dc '0-9'); echo "${v:-0}"; }

log() { echo "$(date '+%F %T') $*" >> "$LOG"; logger -t wifi-recover "$*"; }

[ -d "/sys/class/net/$IF" ] || {
    # 接口不在 = 设备丢失，这是最严重的情况
    if [ -d "/sys/bus/pci/devices/$DEV" ]; then
        log "FAIL-A: $IF 不存在但 PCI 设备还在（power_state=$(cat /sys/bus/pci/devices/$DEV/power_state 2>/dev/null)）—— 需要重启"
    else
        log "FAIL-A: PCI 设备 $DEV 已消失 —— 需要重启"
    fi
    exit 0
}

CARRIER=$(cat /sys/class/net/$IF/carrier 2>/dev/null || echo 1)
TO=$(num "$(cnt 'msgbuf_query_dcmd: Timeout')")
SE=$(num "$(cnt 'scan error (-5)')")
PREV_TO=$(num "$(cat "$TOF" 2>/dev/null || echo "$TO")"); echo "$TO" > "$TOF"
PREV_SE=$(num "$(cat "$SEF" 2>/dev/null || echo "$SE")"); echo "$SE" > "$SEF"
GROW=$((TO - PREV_TO))
SGW=$((SE - PREV_SE))

# NM 连接状态（100 = activated）
NMSTATE=$(nmcli -t -f GENERAL.STATE dev show "$IF" 2>/dev/null | cut -d: -f2 | awk '{print $1}')
IP4=$(ip -4 -o addr show "$IF" 2>/dev/null | grep -oE 'inet [0-9.]+' | awk '{print $2}')

# ── 健康：carrier + NM 已连接 + 有 IP + 无新增功能错误 ──────────────
if [ "$CARRIER" = "1" ] && [ "${NMSTATE:-0}" = "100" ] && [ -n "${IP4:-}" ] && [ "$SGW" -le 0 ] && [ "$GROW" -le 0 ]; then
    [ -f "$ST" ] && { log "OK: 健康（carrier=1 NM=100 ip=$IP4 msgbuf+$GROW scan+$SGW）"; rm -f "$ST"; }
    exit 0
fi

# ── A 型：时钟/链路已死 → 只报警，不自救 ────────────────────────
if dmesg 2>/dev/null | tail -300 | grep -qE "D3cold|No clock|Unable to change power state"; then
    log "FAIL-A: D3cold/No clock/链路死（carrier=$CARRIER NM=${NMSTATE:-?} ip=${IP4:-无}）—— 需要重启整机"
    echo "A $(date +%s)" > "$ST"
    exit 0
fi

# ── B 型：固件失步（msgbuf 或 scan error 增长）────────────────────
# 绝不做 unbind/bind（会进 D3cold 出不来），只做温和 nudge
if [ "$GROW" -gt 0 ] || [ "$SGW" -gt 0 ] || [ "$TO" -gt 20 ]; then
    N=$(num "$(cut -d' ' -f1 "$ST" 2>/dev/null || echo 0)")
    N=$((N + 1)); echo "$N $TO" > "$ST"
    if [ "$N" -le 3 ]; then
        log "NUDGE-B: 固件失步迹象（msgbuf=$TO+$GROW scan=$SE+$SGW carrier=$CARRIER NM=${NMSTATE:-?}）→ 第 $N 次温和 nmcli up"
        nmcli connection up "$CON" >/dev/null 2>&1
    else
        log "FAIL-B: 固件持续失步 $N 次（msgbuf=$TO scan=$SE）—— 本机恢复手段只有重启"
        echo "B $(date +%s)" > "$ST"
    fi
    exit 0
fi

# ── 其余：carrier=1 但 NM 未连上 / 无 IP ────────────────────────
N=$(num "$(cut -d' ' -f1 "$ST" 2>/dev/null || echo 0)")
N=$((N + 1)); echo "$N $TO" > "$ST"

if [ "$N" -le 10 ]; then
    [ "$N" = 1 ] && log "OBSERVE: carrier=$CARRIER NM=${NMSTATE:-?} ip=${IP4:-无} —— 先等 NM 自己重连"
    exit 0
fi

if [ "$N" = 11 ]; then
    log "NUDGE: 10 分钟未恢复，硬件指标正常 → 温和 nmcli connection up"
    nmcli connection up "$CON" >/dev/null 2>&1
elif [ "$N" -ge 20 ]; then
    log "GIVEUP: 20 分钟不通（carrier=$CARRIER）—— 疑似 AP 侧问题，继续观察"
    echo "G $(date +%s)" > "$ST"
fi
