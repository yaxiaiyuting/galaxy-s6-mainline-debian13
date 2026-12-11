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
#   os origin base host kernel uptime bootloader cpu gpu display modem de shell memory swap zram all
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
    all)
        for k in os origin base host kernel uptime bootloader cpu gpu display modem de shell memory swap zram; do
            printf '%-11s %s\n' "$k" "$("$0" "$k")"
        done
        ;;
    *) echo "未知字段: $1 (可用: os origin base host kernel uptime bootloader cpu gpu display modem de shell memory swap zram all)" >&2; exit 1 ;;
esac
