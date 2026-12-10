#!/bin/bash
# G9209 内核 cmdline 安全编辑器
#
# 背景（2026-12-11 实测确认）：
#   cmdline 不在 boot image 的 ANDROID! 头里，而是**直接存在 BOOT 分区里**
#   来自 uniLoader 的一块 .rodata/配置区，紧随其后的是 ramoops 参数
#   （console-size / pmsg-size / ftrace-size / pmsg / prevlog）。
#
#   实测位置（内核 #15 的镜像）：
#     offset 0x17D1428 = 24,974,376
#     原 cmdline 346 字节，其后 6 字节 NUL 填充 → 可用空间 352 字节
#     /proc/cmdline 与此处内容**完全一致**，确认 uniLoader 就读这里。
#
# ⚠️ 可用空间只有 6 字节余量，所以改参数必须做**等价替换**，不能纯追加。
# ⚠️ 改错会刷砖。脚本强制先备份 + 改后回读校验 + 提供 --restore。
#
# 用法：
#   g9209-cmdline-edit.sh show                     # 只看当前内容
#   g9209-cmdline-edit.sh set "<新 cmdline>"        # 写入（自动备份+校验）
#   g9209-cmdline-edit.sh set-preset soak           # 用预设：loglevel=7 + log_buf_len=4M
#   g9209-cmdline-edit.sh restore <备份文件>        # 回滚
#   g9209-cmdline-edit.sh list-backups
set -u

BOOT=/dev/disk/by-partlabel/BOOT
[ -e "$BOOT" ] || BOOT=/dev/sda8
BK_DIR=/root/boot-cmdline-backups
MAX_CMDLINE=352          # 实测可用空间（346 + 6 NUL）

die() { echo "✗ $*" >&2; exit 1; }
info() { echo "  $*"; }

# 自动定位 cmdline 起始 offset：找 "console=" 且后面紧跟 " loglevel=" 的那一处
find_offset() {
    local offs
    offs=$(grep -abo "console=tty0 loglevel" "$BOOT" 2>/dev/null | cut -d: -f1)
    [ -z "$offs" ] && offs=$(grep -abo "console=ttySAC" "$BOOT" 2>/dev/null | head -1 | cut -d: -f1)
    [ -z "$offs" ] && offs=$(grep -abo "console=" "$BOOT" 2>/dev/null | head -1 | cut -d: -f1)
    echo "${offs:-}"
}

cur_cmdline() {
    local off=$1 len
    len=$(dd if="$BOOT" bs=1 skip="$off" count="$MAX_CMDLINE" 2>/dev/null \
          | python3 -c "import sys;d=sys.stdin.buffer.read();i=d.find(b'\x00');print(i if i>0 else len(d))")
    dd if="$BOOT" bs=1 skip="$off" count="$len" 2>/dev/null
}

do_show() {
    local off
    off=$(find_offset)
    [ -z "$off" ] && die "找不到 cmdline 起始位置"
    info "BOOT 分区: $BOOT"
    info "cmdline offset: $off (0x$(printf %X "$off"))"
    info "可用空间: $MAX_CMDLINE 字节"
    local cur; cur=$(cur_cmdline "$off")
    info "当前长度: ${#cur} 字节（剩余 $((MAX_CMDLINE - ${#cur}))）"
    echo
    echo "$cur"
    echo
    info "与 /proc/cmdline 对比: $([ "$cur" = "$(cat /proc/cmdline)" ] && echo '✓ 一致' || echo '⚠ 不一致')"
}

do_backup() {
    mkdir -p "$BK_DIR" || die "无法创建备份目录"
    local f="$BK_DIR/BOOT-$(date +%Y%m%d-%H%M%S).img"
    info "备份 BOOT 分区到 $f ..." >&2
    dd if="$BOOT" of="$f" bs=1M conv=fsync 2>/dev/null || die "备份失败"
    sync
    local a b
    a=$(sha256sum "$BOOT" | awk '{print $1}')
    b=$(sha256sum "$f" | awk '{print $1}')
    [ "$a" = "$b" ] || die "备份校验失败！BOOT=$a 备份=$b"
    info "备份校验通过 sha256=${a:0:16}…  ($(stat -c%s "$f") 字节)" >&2
    echo "$f"
}

do_set() {
    local new="$1"
    local off; off=$(find_offset)
    [ -z "$off" ] && die "找不到 cmdline 起始位置"

    if [ "${#new}" -gt "$MAX_CMDLINE" ]; then
        die "新 cmdline ${#new} 字节，超过可用空间 $MAX_CMDLINE 字节。请做等价替换（删掉一些参数）。"
    fi

    echo "═══ 新 cmdline (${#new} 字节) ═══"
    echo "$new"
    echo

    local bk; bk=$(do_backup) || exit 1
    info "备份: $bk"

    # 记录原内容用于回滚
    local old; old=$(cur_cmdline "$off")
    echo "$old" > "$BK_DIR/last-cmdline.txt"

    # 写入：新内容 + NUL 填满原区域
    info "写入 offset $off ..."
    local pad=$((MAX_CMDLINE - ${#new}))
    {
        printf '%s' "$new"
        head -c "$pad" /dev/zero
    } | dd of="$BOOT" bs=1 seek="$off" conv=fsync 2>/dev/null || die "写入失败"
    sync

    # 回读校验
    local got; got=$(cur_cmdline "$off")
    if [ "$got" != "$new" ]; then
        echo "✗ 回读不一致！" >&2
        echo "  期望: $new" >&2
        echo "  实际: $got" >&2
        echo "  ⇒ 尝试自动回滚..." >&2
        do_restore "$bk"
        exit 1
    fi
    info "回读校验通过 ✓"
    echo
    info "备份保留在: $bk"
    info "重启后生效。若起不来，进 uniLoader 控制台或 TWRP 用备份恢复："
    info "  dd if=$bk of=$BOOT bs=1M conv=fsync"
}

do_restore() {
    local bk="$1"
    [ -f "$bk" ] || die "备份文件不存在: $bk"
    info "从 $bk 恢复 BOOT 分区 ..."
    dd if="$bk" of="$BOOT" bs=1M conv=fsync 2>/dev/null || die "恢复失败"
    sync
    local a b
    a=$(sha256sum "$BOOT" | awk '{print $1}')
    b=$(sha256sum "$bk"  | awk '{print $1}')
    [ "$a" = "$b" ] || die "恢复后校验失败！"
    info "恢复完成并校验通过 sha256=${a:0:16}…"
}

do_preset() {
    case "${1:-}" in
    soak)
        # 目标：拿到完整 WiFi 失步上下文（2026-12-11 依 wifi-desync 子代理实测修正）
        #   loglevel=4 -> loglevel=8   （同长度；level 4 只收 KERN_ERR，dev_info 全丢）
        #   panic_print=0x1f -> 删除   （内核已标弃用，省 16 字节）
        #   log_buf_len=4M             （CONFIG_LOG_BUF_SHIFT=17=128KiB；本次 dmesg
        #                               首行 [531.48] 就是回卷证据）
        #   净变化 0 字节（346 -> 346），仍留 6 字节余量
        #
        # 保留 nokaslr：实测 CONFIG_RANDOMIZE_BASE is not set，它是惰性参数，
        # 内核自己打印 "Unknown kernel command line parameters nokaslr"。
        # docs 里"nokaslr 导致 Attempted to kill init"是 6.x + rodata=off 时期的结论，
        # 对当前构建不成立。
        local cur; cur=$(cur_cmdline "$(find_offset)")
        local new
        new=$(printf '%s' "$cur" | python3 -c "
import sys, re
c = sys.stdin.read()
c = re.sub(r'loglevel=[0-9]+', 'loglevel=8', c)
c = re.sub(r'[ \t]*panic_print=[^ ]+', '', c)
if 'log_buf_len=' not in c:
    c = c + ' log_buf_len=4M'
print(' '.join(c.split()))
")
        echo "=== 预设 soak（2026-12-11 实测修正版）==="
        info "原: $cur"
        info "新: $new"
        info "长度: ${#cur} -> ${#new}（可用 $MAX_CMDLINE）"
        if [ "${#new}" -gt "$MAX_CMDLINE" ]; then
            die "超长 $(( ${#new} - MAX_CMDLINE )) 字节，需进一步删参数"
        fi
        echo
        do_set "$new"
        ;;
    *)
        echo "可用预设: soak"
        echo "  soak —— loglevel=7 + log_buf_len=4M，去 nokaslr（用于抓 WiFi 失步上下文）"
        exit 1
        ;;
    esac
}

cmd="${1:-show}"
case "$cmd" in
    show)      do_show ;;
    set)       [ $# -ge 2 ] || die "用法: $0 set \"<cmdline>\""; do_set "$2" ;;
    set-preset) do_preset "${2:-}" ;;
    restore)   [ $# -ge 2 ] || die "用法: $0 restore <backup.img>"; do_restore "$2" ;;
    list-backups) ls -la "$BK_DIR" 2>/dev/null || echo "  （无备份）" ;;
    *)         echo "用法: $0 {show|set <cmdline>|set-preset soak|restore <bk>|list-backups}"; exit 1 ;;
esac
