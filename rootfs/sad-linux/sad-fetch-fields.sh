#!/bin/bash
# SAD Linux —— fastfetch 字段取值器
#
# 为什么单独一个脚本而不是在 config.jsonc 里写内联 shell：
#   · 每个字段都要带 fallback（不同内核版本 / 有没有桌面环境 / 有没有 zram），
#     内联 shell 会变成不可读的一行
#   · 单独脚本可以直接跑 `sad-fetch-fields.sh <field>` 验证输出对不对
#   · config.jsonc 里只需一行 `{ "type": "command", "shell": "… gpu" }`
#
# 用法： sad-fetch-fields.sh <field>
#   os origin base host kernel uptime bootloader cpu gpu display modem de terminal shell
#   packages locale memory swap zram disk localip battery all
set -u

get() { printf '%s\n' "${1:-未知}"; }

f_os()     { get "SAD Linux 1.0 (SAD Ain't Dead)"; }
f_origin() { get "Samsung Actually Disaster"; }

f_base() {
    local pretty arch
    # shellcheck disable=SC1091
    . /etc/os-release 2>/dev/null || true
    pretty=${PRETTY_NAME:-Debian GNU/Linux}
    arch=$(uname -m 2>/dev/null || echo aarch64)
    get "$pretty $arch"
}

f_host() {
    local m outer inner model
    m=$(tr -d '\0' < /proc/device-tree/model 2>/dev/null)
    if [ -z "$m" ]; then
        get "$(hostname 2>/dev/null || echo unknown)"
        return
    fi
    # 设备树里的 model 形如：
    #   "Samsung Galaxy S6 (SM-G9209 / zeroflte)"
    # 我们要的是产品名 + 型号，丢掉板级代号（zeroflte）：
    #   "Samsung Galaxy S6 (SM-G9209)"
    case "$m" in
        *"("*")"*)
            outer=${m%%(*}                  # "Samsung Galaxy S6 "
            outer=${outer% }                # 去掉尾空格
            inner=${m##*(}                  # "SM-G9209 / zeroflte)"
            inner=${inner%)*}               # "SM-G9209 / zeroflte"
            model=${inner%% *}              # "SM-G9209"（斜杠前第一段）
            get "${outer} (${model})"
            ;;
        *)
            get "$m"
            ;;
    esac
}

f_kernel() { get "$(uname -sr 2>/dev/null)"; }

f_bootloader() {
    # 本机启动链固定是 S-Boot → uniLoader；如果拿不到证据就退回这句话
    get "S-Boot -> uniLoader"
}

f_cpu() {
    local hw n maxmhz
    # ARM 的 /proc/cpuinfo 没有 x86 那个 "model name"，用 Hardware 或 compatible
    hw=$(awk -F': ' '/^Hardware|^model name|^Processor/{print $2; exit}' /proc/cpuinfo 2>/dev/null)
    [ -z "${hw:-}" ] && hw=$(tr -d '\0' < /proc/device-tree/compatible 2>/dev/null | tr '\0' '\n' | head -1)
    case "$hw" in
        *"Exynos 7420"*|*exynos7420*) hw="Exynos 7420" ;;
        "") hw="unknown" ;;
    esac
    n=$(nproc 2>/dev/null || echo 0)
    # 大核 (cpu4) 的 max freq 才是标称 2.1 GHz
    maxmhz=$(cat /sys/devices/system/cpu/cpu4/cpufreq/cpuinfo_max_freq 2>/dev/null)
    if [ -n "${maxmhz:-}" ]; then
        maxmhz=$(awk -v k="$maxmhz" 'BEGIN{printf "%.2f", k/1000000}')
    else
        maxmhz=""
    fi
    if [ -n "$maxmhz" ]; then
        get "$hw ($n) @ ${maxmhz} GHz"
    else
        get "$hw ($n)"
    fi
}

f_gpu() {
    local pan drv comp mali mesa

    # 本机有三个 DRM 节点：card0 = exynos-drm（显示控制器），
    # card1 / renderD128 = panfrost（Mali T760 的 mainline 驱动）。
    # 所以要遍历所有 card 找 driver 名为 panfrost 的那个。
    for c in /sys/class/drm/card*/; do
        d=$(readlink "$c/device/driver" 2>/dev/null | xargs -r basename 2>/dev/null)
        [ "$d" = "panfrost" ] && { pan=$c; break; }
    done

    if [ -n "${pan:-}" ]; then
        # 型号从 device tree 的 compatible 里取（含 "arm,mali-t760"）
        comp=$(tr -d '\0' < /sys/bus/platform/devices/14ac0000.gpu/of_node/compatible 2>/dev/null | tr '\0' ' ')
        case "$comp" in
            *mali-t760*) mali="Mali-T760 MP8" ;;   # S6 的 T760 是 MP8
            *mali-t7*)   mali="Mali-T7xx" ;;
            *)           mali="Mali" ;;
        esac
        mesa=$(dpkg-query -W -f='${Version}' libgl1-mesa-dri 2>/dev/null)
        [ -z "${mesa:-}" ] && mesa=$(dpkg-query -W -f='${Version}' mesa-libgallium 2>/dev/null)
        mesa=${mesa%%-*}          # 25.0.7-2+deb13u1 → 25.0.7
        if [ -n "${mesa:-}" ]; then
            get "$mali (Panfrost / Mesa $mesa)"
        else
            get "$mali (Panfrost)"
        fi
    else
        # 没有 panfrost 就退回第一个 card 的驱动名
        drv=$(readlink /sys/class/drm/card0/device/driver 2>/dev/null | xargs -r basename 2>/dev/null)
        get "${drv:-unknown}"
    fi
}

f_display() {
    local res rate drm
    # 分辨率：优先取已连接输出的 modes 第一行
    res=$(for m in /sys/class/drm/card*-*/modes; do
              [ -s "$m" ] && { head -1 "$m"; break; }
          done 2>/dev/null)
    [ -z "${res:-}" ] && res=$(cat /sys/class/graphics/fb0/virtual_size 2>/dev/null | tr ',' 'x')
    # 刷新率
    # 本机是 DSI 面板，没有 EDID，/sys 里拿不到刷新率。
    # DSIM 单通道驱动 1440x2560 的固定时序就是 60 Hz，所以兜底写 60；
    # 如果将来接 HDMI 且 /sys 能给出值，会优先用真值。
    rate=$(for m in /sys/class/drm/card*-*/modes; do
               f="${m%modes}mode"; [ -s "$f" ] && { head -1 "$f"; break; }
           done 2>/dev/null)
    [ -z "${rate:-}" ] && rate=60
    # DRM 驱动名（exynos-drm → DECON/DSIM 是这条链路的两个 IP）
    drm=$(grep -o 'DRIVER=[^ ]*' /sys/class/drm/card0/device/uevent 2>/dev/null | cut -d= -f2)
    case "$drm" in
        exynos-drm) drm="DECON7/DSIM" ;;
        "") drm="" ;;
    esac
    if [ -n "${res:-}" ]; then
        if [ -n "${rate:-}" ]; then
            get "${res} @ ${rate} Hz${drm:+ [$drm]}"
        else
            get "${res}${drm:+ [$drm]}"
        fi
    else
        get "${drm:-未知}"
    fi
}

f_modem() {
    # 有没有 MDM9635：看 PCIe1 上有没有 0001:01:00.0（17cb:0300 = Qualcomm）
    if [ -e /sys/bus/pci/devices/0001:01:00.0 ] || [ -e /dev/wwan0qmi0 ]; then
        get "Qualcomm MDM9635 (4G LTE / VoLTE / SMS)"
    else
        get "Qualcomm MDM9635（未枚举）"
    fi
}

f_de() {
    local v session
    # GNOME 版本
    v=$(gnome-shell --version 2>/dev/null | grep -oE '[0-9]+\.[0-9]+' | head -1)
    case "${XDG_SESSION_TYPE:-}" in
        wayland) session="Wayland" ;;
        x11)     session="X11" ;;
        *)       session="" ;;
    esac
    [ -z "${v:-}" ] && v=$(cat /usr/share/gnome/gnome-version.xml 2>/dev/null | grep -oE '<version>[0-9.]+' | grep -oE '[0-9.]+' | head -1)
    if [ -n "${v:-}" ]; then
        get "GNOME ${v}${session:+ ($session)}"
    else
        get "未知"
    fi
}

f_shell() {
    local sh
    sh=$(basename "${SHELL:-/bin/bash}")
    case "$sh" in
        bash) get "bash ${BASH_VERSION%%(*}" ;;
        *)    get "$sh" ;;
    esac
}

# 把 kB 变成人类可读（<1 GiB 用 MiB，否则 GiB 带一位小数）
human_kb() {
    awk -v k="${1:-0}" 'BEGIN{
        if (k >= 1048576) printf "%.2f GiB", k/1048576;
        else              printf "%.0f MiB", k/1024;
    }'
}

f_memory() {
    local total avail used pct
    read -r total avail < <(awk '/^MemTotal:/{t=$2} /^MemAvailable:/{a=$2} END{print t, a}' /proc/meminfo)
    if [ -z "${total:-}" ] || [ -z "${avail:-}" ]; then
        get "未知"; return
    fi
    used=$(( total - avail ))
    # 百分比按 used/total 算，和 free(1) 的 used 口径一致
    pct=$(awk -v u="$used" -v t="$total" 'BEGIN{printf "%d", (t>0 ? u*100/t : 0)}')
    get "$(human_kb "$used") / $(human_kb "$total") (${pct}%)"
}

# Swap：把 /proc/swaps 里所有条目汇总（本机是 /swapfile + /dev/zram0 两块）
f_swap() {
    local total used pct parts zused
    read -r total used < <(awk 'NR>1 {t+=$3; u+=$4} END{printf "%d %d", t, u}' /proc/swaps 2>/dev/null)
    [ -z "${total:-}" ] && total=0
    [ -z "${used:-}" ] && used=0
    if [ "$total" = "0" ]; then
        get "无"; return
    fi
    pct=$(awk -v u="$used" -v t="$total" 'BEGIN{printf "%d", (t>0 ? u*100/t : 0)}')
    parts=$(awk 'NR>1 {printf "%s%s", (n++ ? " + " : ""), $1}' /proc/swaps 2>/dev/null)
    get "$(human_kb "$used") / $(human_kb "$total") (${pct}%) · ${parts}"
}

# zram 明细：原始大小 → 压缩后大小（压缩比，算法）
# mm_stat 的字段顺序（内核 4.19+ 稳定）：
#   orig_data_size compr_data_size mem_used_total mem_limit mem_used_max same_pages ...
f_zram() {
    local z=/sys/block/zram0 orig compr algo ratio pct
    if [ ! -d "$z" ]; then
        get "未启用"; return
    fi
    read -r orig compr < <(awk '{print $1, $2}' "$z/mm_stat" 2>/dev/null)
    if [ -z "${orig:-}" ] || [ "${orig:-0}" = "0" ]; then
        # 还没有页面被压过
        algo=$(grep -oE '\[[a-z0-9_-]+' "$z/comp_algorithm" 2>/dev/null | tr -d '[')
        get "空（${algo:-?}，容量 $(human_kb "$(cat $z/disksize 2>/dev/null || echo 0)" 2>/dev/null || echo 0)）"
        return
    fi
    algo=$(grep -oE '\[[a-z0-9_-]+' "$z/comp_algorithm" 2>/dev/null | tr -d '[')
    ratio=$(awk -v o="$orig" -v c="$compr" 'BEGIN{printf "%.1f", (c>0 ? o/c : 0)}')
    # 省下多少：1 - compr/orig
    pct=$(awk -v o="$orig" -v c="$compr" 'BEGIN{printf "%d", (o>0 ? (1 - c/o)*100 : 0)}')
    get "$(human_kb $((orig / 1024))) → $(human_kb $((compr / 1024)))（${ratio}:1，省 ${pct}%，${algo:-?}）"
}

f_uptime() {
    local s d h m
    s=$(awk '{printf "%d", $1}' /proc/uptime 2>/dev/null)
    [ -z "${s:-}" ] && { get "未知"; return; }
    d=$(( s / 86400 )); h=$(( (s % 86400) / 3600 )); m=$(( (s % 3600) / 60 ))
    if [ "$d" -gt 0 ]; then
        get "${d} 天 ${h} 小时 ${m} 分"
    elif [ "$h" -gt 0 ]; then
        get "${h} 小时 ${m} 分"
    else
        get "${m} 分"
    fi
}

# Packages：dpkg 已装数（对照 CachyOS 的 "2105 (pacman)"）
f_packages() {
    local n
    n=$(dpkg-query -W -f='${Package}\n' 2>/dev/null | wc -l)
    [ "${n:-0}" = "0" ] && { get "未知"; return; }
    get "$n (dpkg)"
}

# Disk：根分区用量（对照 CachyOS 的 "791.69 GiB / 931.01 GiB (85%) - btrfs"）
f_disk() {
    local used size pct fstype src
    read -r used size pct < <(df -B1 --output=used,size,pcent / 2>/dev/null | tail -1)
    if [ -z "${used:-}" ]; then
        get "未知"; return
    fi
    pct=${pct%\%}
    fstype=$(findmnt -no FSTYPE / 2>/dev/null)
    src=$(findmnt -no SOURCE / 2>/dev/null)
    get "$(human_kb $((used / 1024))) / $(human_kb $((size / 1024))) (${pct}%) - ${fstype:-?} (${src:-?})"
}

# Local IP：所有非 lo 的 v4 地址（对照 CachyOS 的 "Local IP (wlan0): 192.168.5.32/24"）
f_localip() {
    local out
    out=$(ip -4 -o addr show 2>/dev/null | awk '$2 != "lo" {printf "%s%s %s", (n++ ? " · " : ""), $2, $4}')
    if [ -z "$out" ]; then
        # 退回 ifconfig
        out=$(ifconfig 2>/dev/null | awk '/^[a-z]/{iface=$1} /inet /{if (iface!="lo:" ) printf "%s%s %s", (n++?" · ":""), iface, $2}' | tr -d ':')
    fi
    get "${out:-无}"
}

# Battery：容量 + 充电状态 + 电压 + 温度 + 健康度
# 本机是 max77843-fuelgauge（Battery）+ max77843-charger（Mains）
f_battery() {
    local batt=""
    for b in /sys/class/power_supply/*/; do
        [ "$(cat "$b/type" 2>/dev/null)" = "Battery" ] && { batt=$b; break; }
    done
    if [ -z "$batt" ]; then
        get "未检测到"; return
    fi
    local cap status full design volt temp mains out
    cap=$(cat "$batt/capacity" 2>/dev/null)
    status=$(cat "$batt/status" 2>/dev/null)
    full=$(cat "$batt/charge_full" 2>/dev/null)
    design=$(cat "$batt/charge_full_design" 2>/dev/null)
    volt=$(cat "$batt/voltage_now" 2>/dev/null)
    temp=$(cat "$batt/temp" 2>/dev/null)
    # 交流/电池是否在供电
    mains=""
    for b in /sys/class/power_supply/*/; do
        t=$(cat "$b/type" 2>/dev/null)
        case "$t" in
            Mains) [ "$(cat $b/online 2>/dev/null)" = "1" ] && mains="AC 已接" ;;
            USB)   [ -z "$mains" ] && [ "$(cat $b/online 2>/dev/null)" = "1" ] && mains="USB 已接" ;;
        esac
    done

    out="${cap:-?}%"
    # 中文状态名
    case "${status:-}" in
        Charging)    status="充电中" ;;
        Discharging) status="放电中" ;;
        Full)        status="已充满" ;;
        "Not charging") status="未充电" ;;
        Unknown)     status="未知" ;;
    esac
    local tags=""
    [ -n "$mains" ] && tags="$mains"
    [ -n "${status:-}" ] && tags="${tags:+$tags, }$status"
    [ -n "$tags" ] && out="$out [$tags]"

    # 电压（µV → V）
    [ -n "${volt:-}" ] && [ "${volt:-0}" != "0" ] && \
        out="$out $(awk -v v="$volt" 'BEGIN{printf "%.2fV", v/1000000}')"
    # 温度（0.1°C → °C）
    [ -n "${temp:-}" ] && [ "${temp:-0}" != "0" ] && \
        out="$out $(awk -v t="$temp" 'BEGIN{printf "%.1f°C", t/10}')"
    # 健康度（charge_full / charge_full_design）
    if [ -n "${full:-}" ] && [ -n "${design:-}" ] && [ "${design:-0}" != "0" ]; then
        out="$out 健康 $(awk -v f="$full" -v d="$design" 'BEGIN{printf "%d%%", f*100/d}')"
        out="$out ($(awk -v f="$full" 'BEGIN{printf "%.0f", f/1000}')/$(awk -v d="$design" 'BEGIN{printf "%.0f", d/1000}') mAh)"
    fi
    get "$out"
}

f_locale() {
    # 优先顺序：会话变量 → /etc/locale.conf → /etc/default/locale → locale 命令
    #
    # ⚠️ 两个坑（都实测踩过）：
    #   1. fastfetch 的 command 模块给子进程设了 LC_ALL=C 之类，
    #      所以「LC_ALL 非空」不代表用户真的配了 locale ——
    #      必须先把 C / POSIX 这种"没配置"的值丢掉，再去找系统配置。
    #   2. 在 ssh -tt / 无 LANG 的环境里，`locale` 命令自己也报 C，
    #      那是默认值不是系统设置，不能当成有效值。

    local l cand
    for cand in "${LC_ALL:-}" "${LC_MESSAGES:-}" "${LANG:-}"; do
        case "$cand" in
            ""|C|POSIX|C.*|POSIX.*) continue ;;   # 丢掉"没配置"的值
        esac
        l=$cand
        break
    done

    if [ -z "${l:-}" ]; then
        l=$(awk -F= '/^LANG=/{gsub(/"/, "", $2); print $2; exit}' /etc/locale.conf 2>/dev/null)
    fi
    if [ -z "${l:-}" ]; then
        l=$(awk -F= '/^LANG=/{gsub(/"/, "", $2); print $2; exit}' /etc/default/locale 2>/dev/null)
    fi
    if [ -z "${l:-}" ]; then
        l=$(locale 2>/dev/null | awk -F= '/^LANG=/{print $2; exit}')
    fi
    case "${l:-}" in
        ""|C|POSIX|C.*|POSIX.*) l="" ;;
    esac
    get "${l:-未设置}"
}

# Terminal：优先用终端自己报的环境变量，退回 $TERM
f_terminal() {
    local name=""
    # VTE 系（gnome-terminal / tilix / xfce4-terminal …）都会设 VTE_VERSION
    if [ -n "${VTE_VERSION:-}" ]; then
        name="gnome-terminal"
        v=$(dpkg-query -W -f='${Version}' gnome-terminal 2>/dev/null)
        [ -n "$v" ] && name="$name ${v%%-*}"
        name="$name (VTE ${VTE_VERSION})"
    elif [ -n "${KONSOLE_VERSION:-}" ]; then
        name="konsole ${KONSOLE_VERSION}"
    elif [ -n "${TERM_PROGRAM:-}" ]; then
        name="$TERM_PROGRAM${TERM_PROGRAM_VERSION:+ $TERM_PROGRAM_VERSION}"
    elif [ -n "${ALACRITTY_SOCKET:-}" ]; then
        name="alacritty"
    elif [ -n "${KITTY_WINDOW_ID:-}" ]; then
        name="kitty"
    elif [ -n "${WT_SESSION:-}" ]; then
        name="Windows Terminal"
    fi
    # 都取不到就用 $TERM（SSH / tty 常见）
    [ -z "$name" ] && name="${TERM:-unknown}"
    get "$name"
}

# ── 简版（窄终端用）─────────────────────────────────────────────
# 调用方式： sad-fetch-fields.sh <field> short
# 目的：80 列的终端里，logo 占 29 + padding，key 占 8，值只剩 ~42 字符，
#       把长字段压到能放下的长度。
f_short() {
    case "$1" in
        gpu)      # "Mali-T760 MP8 (Panfrost / Mesa 25.0.7)" → "Mali-T760 MP8"
                  f_gpu | sed -e 's/ *(Panfrost.*$//' ;;
        display)  # "1440x2560 @ 60 Hz [DECON7/DSIM]" → "1440x2560 @ 60 Hz"
                  f_display | sed -e 's/ *\[[^]]*\]$//' ;;
        modem)    # "Qualcomm MDM9635 (4G LTE / VoLTE / SMS)" → "MDM9635 (LTE/VoLTE)"
                  f_modem | sed -e 's/^Qualcomm //' -e 's/ *4G LTE \/ VoLTE \/ SMS/LTE\/VoLTE/' \
                          -e 's/（未枚举）//' ;;
        battery)  # "94% [AC 已接, 充电中] 3.89V 29.1°C 健康 88% (2264/2546 mAh)"
                  #   → "94% 充电中 29.1°C"
                  f_battery | sed -e 's/\[AC 已接, /[/' -e 's/\[//' -e 's/\]//' \
                              -e 's/ *[0-9.]\+V */ /' -e 's/ 健康.*$//' \
                              -e 's/  */ /g' -e 's/^ *//' -e 's/ *$//' ;;
        swap)     # "475 MiB / 11.00 GiB (4%) · /swapfile + /dev/zram0" → "475 MiB / 11.0 GiB (4%)"
                  f_swap | sed -e 's/ · .*$//' ;;
        zram)     # "464 MiB → 162 MiB（2.9:1，省 65%，lz4）" → "464→162 MiB 2.9:1 lz4"
                  f_zram | sed -e 's/ MiB → /→/' -e 's/ MiB（/ /' -e 's/:1，省 [0-9]*%，/:1 /' \
                             -e 's/）/ /' -e 's/  */ /g' -e 's/^ *//' -e 's/ *$//' ;;
        host)     # "Samsung Galaxy S6 (SM-G9209)" → 保持（28 字符，放得下）
                  f_host ;;
        kernel)   # "Linux 7.4.0-rc5-dirty-camera" → 去掉 "Linux "
                  f_kernel | sed -e 's/^Linux //' ;;
        uptime)   f_uptime ;;
        os|origin|base|cpu|de|memory|terminal|shell|packages|locale|disk|localip|bootloader)
                  "f_$1" ;;
        *)        echo "short 不支持: $1" >&2; return 1 ;;
    esac
}

# 第二个参数为 short 时走压缩版
if [ "${2:-}" = "short" ]; then
    f_short "$1"
    exit $?
fi

case "${1:-all}" in
    os)         f_os ;;
    origin)     f_origin ;;
    base)       f_base ;;
    host)       f_host ;;
    kernel)     f_kernel ;;
    bootloader) f_bootloader ;;
    cpu)        f_cpu ;;
    gpu)        f_gpu ;;
    display)    f_display ;;
    modem)      f_modem ;;
    de)         f_de ;;
    shell)      f_shell ;;
    memory)     f_memory ;;
    swap)       f_swap ;;
    zram)       f_zram ;;
    uptime)     f_uptime ;;
    packages)   f_packages ;;
    disk)       f_disk ;;
    localip)    f_localip ;;
    battery)    f_battery ;;
    locale)     f_locale ;;
    terminal)   f_terminal ;;
    all)
        for k in os origin base host kernel uptime bootloader cpu gpu display modem de terminal shell packages locale memory swap zram disk localip battery; do
            printf '%-11s %s\n' "$k" "$("$0" "$k")"
        done
        ;;
    *) echo "未知字段: $1" >&2; echo "可用: os origin base host kernel uptime bootloader cpu gpu display modem de terminal shell packages locale memory swap zram disk localip battery all" >&2; exit 1 ;;
esac
