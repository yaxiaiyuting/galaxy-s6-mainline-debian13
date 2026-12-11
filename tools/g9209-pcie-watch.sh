#!/bin/bash
# G9209 PCIe0（WiFi）失联瞬间抓现场
#
# 背景
# ----
# WiFi 的死法是"静默断链"：PCIe0 的 DBI/config 寄存器域整体读回 0xffffffff，
# 端点与根端口同时失联，modem（PCIe1，同驱动同代码路径）正常。
# 没有任何 PCIe 错误中断、没有 AER 记录、没有 LINK_DOWN —— 硬件不再响应，
# 但不报错。IRQ58（brcmf 的 MSI）从失联那一刻起完全冻结。
#
# 已排除：内核/DTB 变化（同 sha256）、后摄 probe、S2MPB02 BUCK2（它是
#         VDDD_CORE_0.8V_COMP，后摄 companion ISP 供电）。
#
# 因此必须在"从正常变 0xff"的那一瞬间抓到全部上下文。本脚本每 0.25 秒
# 同时采样 PCIe 寄存器、所有 regulator 状态、FSYS1 时钟，一旦检测到
# 端点 config 变成 0xffffffff，立刻 dump 前后若干帧。
#
# 用法
# ----
#   g9209-pcie-watch.sh start [采样间隔毫秒=250] [最多跑多少秒=43200]
#   g9209-pcie-watch.sh status
#   g9209-pcie-watch.sh stop
#   g9209-pcie-watch.sh report
#
# 建议开机自启（用 systemd-run 或装成 service），这样早期故障也能抓。
set -u

DIR=/var/log/g9209-pcie-watch
PIDF=$DIR/watch.pid
LIVE=$DIR/live.log
EVT=$DIR/event-$(date +%Y%m%d-%H%M%S).log
IF=wlp1s0
EP=0000:01:00.0
RP=0000:00:00.0

mkdir -p "$DIR"

sample_once() {
    local ts ep rp irq58 to sig nm
    ts=$(date '+%F %T.%3N')
    ep=$(setpci -s "$EP" 00.l 2>/dev/null || echo ERR)
    rp=$(setpci -s "$RP" 00.l 2>/dev/null || echo ERR)
    irq58=$(awk '/DW-PCI-MSI-0000:01:00.0/ {s=0; for(i=2;i<=9;i++) s+=$i; print s; exit}' /proc/interrupts 2>/dev/null)
    to=$(dmesg 2>/dev/null | grep -c 'msgbuf_query_dcmd: Timeout')
    sig=$(iw dev "$IF" link 2>/dev/null | awk '/signal:/{print $2}')
    nm=$(nmcli -t -f GENERAL.STATE dev show "$IF" 2>/dev/null | cut -d: -f2 | cut -d' ' -f1)
    echo "S $ts ep=$ep rp=$rp irq58=${irq58:-0} to=${to:-0} sig=${sig:-na} nm=${nm:-?}"
}

sample_regs() {
    local ts
    ts=$(date '+%F %T.%3N')
    echo "R $ts --- regulator states ---"
    for d in /sys/class/regulator/regulator.*/; do
        local n s
        n=$(cat "$d/name" 2>/dev/null)
        s=$(cat "$d/state" 2>/dev/null)
        [ -n "$n" ] && echo "R $ts $n=$s"
    done
    echo "R $ts --- FSYS1 clocks ---"
    grep -E "sclk_phy_fsys1|aclk_fsys1_200|oscclk_phy_clkout" /sys/kernel/debug/clk/clk_summary 2>/dev/null \
        | awk -v ts="$ts" '{printf "R %s clk %s en=%s\n", ts, $1, $2}'
    echo "R $ts --- pcie link ---"
    for f in current_link_speed current_link_width power_state; do
        echo "R $ts $f=$(cat /sys/bus/pci/devices/$EP/$f 2>/dev/null)"
    done
}

do_start() {
    local ival=${1:-250} dur=${2:-43200}
    if [ -f "$PIDF" ] && kill -0 "$(cat "$PIDF")" 2>/dev/null; then
        echo "已在运行 PID $(cat "$PIDF")"; exit 0
    fi
    # 采样间隔换算成秒的小数
    local sleep_s
    sleep_s=$(awk -v ms="$ival" 'BEGIN{printf "%.3f", ms/1000}')
    (
        echo $$ > "$PIDF"
        local prev_ep="" prev_ok=1 start now fails=0
        start=$(date +%s)
        echo "# watch start $(date '+%F %T') interval=${ival}ms" > "$LIVE"
        while :; do
            now=$(date +%s)
            [ $((now - start)) -ge "$dur" ] && { echo "# timeout" >> "$LIVE"; break; }
            local l
            l=$(sample_once)
            echo "$l" >> "$LIVE"
            local ep
            ep=$(echo "$l" | sed -n 's/.*ep=\([^ ]*\).*/\1/p')

            # 判定失联：从"非 ffffffff"变成"ffffffff"
            if [ "$ep" = "ffffffff" ] && [ "$prev_ok" = "1" ]; then
                {
                    echo "===== ★ PCIe0 失联检测到 $(date '+%F %T.%3N') ====="
                    echo "    上一帧 ep=$prev_ep  本帧 ep=$ep"
                    echo "    --- 最近 40 帧采样 ---"
                    tail -40 "$LIVE" | sed 's/^/    /'
                    echo "    --- 失联时全量寄存器/时钟快照 ---"
                    sample_regs | sed 's/^/    /'
                    echo "    --- dmesg 最后 60 行 ---"
                    dmesg | tail -60 | sed 's/^/    /'
                    echo "    --- 当前在跑的进程（看谁在调 regulator/clk）---"
                    ps -eo pid,stat,etime,comm --sort=-start_time 2>/dev/null | head -20 | sed 's/^/    /'
                    echo "    --- 中断计数 ---"
                    grep -E "DW-PCI-MSI-0000|exynos7420-pcie" /proc/interrupts | sed 's/^/    /'
                    echo "===== 抓现场结束 ====="
                } >> "$EVT" 2>&1
                prev_ok=0
                fails=$((fails+1))
            fi
            # 恢复检测
            if [ "$ep" != "ffffffff" ] && [ "$prev_ok" = "0" ]; then
                echo "# 恢复到 ep=$ep $(date '+%F %T')" >> "$EVT"
                prev_ok=1
            fi
            [ "$ep" != "ffffffff" ] && prev_ep=$ep
            sleep "$sleep_s"
        done
        rm -f "$PIDF"
    ) &
    sleep 1
    echo "已启动 PID $(cat "$PIDF" 2>/dev/null)"
    echo "  实时日志: $LIVE"
    echo "  现场记录: $EVT"
}

do_status() {
    if [ -f "$PIDF" ] && kill -0 "$(cat "$PIDF")" 2>/dev/null; then
        echo "运行中 PID $(cat "$PIDF")"
        echo "  采样帧数: $(grep -c '^S ' "$LIVE" 2>/dev/null)"
        echo "  最近 3 帧:"; tail -3 "$LIVE" 2>/dev/null | sed 's/^/    /'
        echo "  现场文件: $(ls -t $DIR/event-*.log 2>/dev/null | head -1)"
    else
        echo "未运行"
    fi
}

do_stop() {
    if [ -f "$PIDF" ]; then
        kill "$(cat "$PIDF")" 2>/dev/null && echo "已停止 PID $(cat "$PIDF")"
        rm -f "$PIDF"
    else
        echo "未运行"
    fi
}

do_report() {
    local f
    f=$(ls -t $DIR/event-*.log 2>/dev/null | head -1)
    if [ -n "$f" ]; then
        echo "=== 最近一次失联现场: $f ==="
        cat "$f"
    else
        echo "还没有抓到失联事件"
        echo "  实时采样: $(wc -l < "$LIVE" 2>/dev/null) 帧"
        tail -5 "$LIVE" 2>/dev/null
    fi
}

case "${1:-status}" in
    start)   do_start "${2:-250}" "${3:-43200}" ;;
    status)  do_status ;;
    stop)    do_stop ;;
    report)  do_report ;;
    *) echo "用法: $0 {start [间隔ms] [时长s]|status|stop|report}"; exit 1 ;;
esac
