#!/bin/bash
# SAD Linux —— fastfetch 一键安装
#
# 装什么
# ------
#   /usr/local/bin/sad-fetch-fields.sh           字段取值器（13 个字段，每个都带 fallback）
#   /usr/local/bin/sad-fetch                     快捷方式：跑一次 fastfetch
#   <home>/.config/fastfetch/sad.txt             17×29 死鱼眼企鹅（带 $1..$4 调色占位符）
#   <home>/.config/fastfetch/sad-plain.txt       同图案无着色版（用于 vim/motd 之类）
#   <home>/.config/fastfetch/config.jsonc        fastfetch 配置
#   <home>/.bashrc                               追加一段守卫式钩子（交互式 shell 才跑）
#
# 用法
# ----
#   sudo ./setup-sad-linux.sh                 # 装给 root
#   sudo ./setup-sad-linux.sh --user alice    # 装给普通用户 alice
#   sudo ./setup-sad-linux.sh --hostname      # 顺手把 hostname 改成 sad（fastfetch 标题显示 root@sad）
#   ./setup-sad-linux.sh --uninstall          # 摘掉 .bashrc 钩子和配置（保留 sad-fetch-fields.sh）
#   ./setup-sad-linux.sh --check              # 只检查依赖与现有状态，不改任何东西
#
# 依赖：fastfetch（Debian: apt install fastfetch）
set -euo pipefail

SRC=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
BIN=/usr/local/bin
TARGET_USER=root
SET_HOSTNAME=0
ACTION=install

BEGIN_MARK="# ── SAD Linux ─"
END_MARK="# ───────────────────────────────────────────────────────────────────────"

die() { echo "setup-sad-linux: $*" >&2; exit 1; }
say() { echo "  $*"; }

while [ $# -gt 0 ]; do
    case "$1" in
        --user)     TARGET_USER=${2:?--user 需要用户名}; shift 2 ;;
        --hostname) SET_HOSTNAME=1; shift ;;
        --uninstall) ACTION=uninstall; shift ;;
        --check)    ACTION=check; shift ;;
        -h|--help)  sed -n '2,22p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *)          die "未知参数: $1（--help 看用法）" ;;
    esac
done

HOME_DIR=$(getent passwd "$TARGET_USER" | cut -d: -f6)
[ -n "${HOME_DIR:-}" ] && [ -d "$HOME_DIR" ] || die "用户 $TARGET_USER 不存在或没有 home 目录"
FF_DIR="$HOME_DIR/.config/fastfetch"
BASHRC="$HOME_DIR/.bashrc"

need_root() { [ "$(id -u)" = "0" ] || die "需要 root（装到 $BIN 和 $HD 需要写权限）"; }

do_check() {
    echo "=== 依赖 ==="
    if command -v fastfetch >/dev/null 2>&1; then
        say "✓ fastfetch $(fastfetch --version 2>/dev/null | head -1 | awk '{print $2}')"
    else
        say "✗ 缺 fastfetch —— apt install fastfetch"
    fi
    echo "=== 源文件 ==="
    for f in sad-fetch-fields.sh config.jsonc sad.txt sad-plain.txt bashrc-snippet.sh; do
        [ -f "$SRC/$f" ] && say "✓ $f" || say "✗ 缺 $f"
    done
    echo "=== 目标状态（用户 $TARGET_USER，home=$HOME_DIR）==="
    [ -x "$BIN/sad-fetch-fields.sh" ] && say "已装 $BIN/sad-fetch-fields.sh" || say "未装 sad-fetch-fields.sh"
    [ -f "$FF_DIR/config.jsonc" ]      && say "已装 $FF_DIR/config.jsonc（全版）"      || say "未装 config.jsonc"
    [ -f "$FF_DIR/config-lite.jsonc" ] && say "已装 $FF_DIR/config-lite.jsonc（简版）" || say "未装 config-lite.jsonc"
    if grep -qF "$BEGIN_MARK" "$BASHRC" 2>/dev/null; then
        say "已装 .bashrc 钩子"
    else
        say "未装 .bashrc 钩子"
    fi
    echo "=== 字段自检 ==="
    if [ -x "$BIN/sad-fetch-fields.sh" ]; then
        "$BIN/sad-fetch-fields.sh" all | sed 's/^/  /'
    else
        say "（未安装，跳过）"
    fi
}

do_uninstall() {
    need_root
    echo "== 摘钩子 =="
    if grep -qF "$BEGIN_MARK" "$BASHRC" 2>/dev/null; then
        # 用 awk 精确删掉 BEGIN..END 之间的块（含两端标记）
        awk -v b="$BEGIN_MARK" -v e="$END_MARK" '
            index($0, b) { skip = 1 }
            !skip { print }
            index($0, e) && skip { skip = 0 }
        ' "$BASHRC" > "$BASHRC.sadtmp" && mv "$BASHRC.sadtmp" "$BASHRC"
        say "✓ 已从 $BASHRC 摘掉钩子"
    else
        say "（$BASHRC 里没有钩子）"
    fi
    echo "== 删配置 =="
    rm -f "$FF_DIR/config.jsonc" "$FF_DIR/config-lite.jsonc" "$FF_DIR/sad.txt" "$FF_DIR/sad-plain.txt" \
          "$BIN/sad-fetch" "$BIN/sad-fetch-lite"
    say "✓ 已删 $FF_DIR/{config.jsonc,config-lite.jsonc,sad.txt,sad-plain.txt}"
    say "✓ 已删 $BIN/{sad-fetch,sad-fetch-lite}"
    say "（保留 $BIN/sad-fetch-fields.sh，它本身无害）"
    echo "== hostname 不动 =="
    say "当前 hostname: $(hostname)（要改回来：hostnamectl set-hostname <名字>）"
}

do_install() {
    need_root
    command -v fastfetch >/dev/null 2>&1 || die "缺 fastfetch，先 apt install fastfetch"

    echo "== 1/5 字段取值器 + 两个快捷命令 =="
    install -m 0755 "$SRC/sad-fetch-fields.sh" "$BIN/sad-fetch-fields.sh"
    # sad-fetch：全版（22 字段）
    cat > "$BIN/sad-fetch" << 'WRAP'
#!/bin/sh
# SAD Linux —— 全版 fastfetch（22 字段）
exec fastfetch --config "${HOME:-/root}/.config/fastfetch/config.jsonc" "$@"
WRAP
    # sad-fetch-lite：简版（14 字段，和 logo 齐平）
    cat > "$BIN/sad-fetch-lite" << 'WRAP'
#!/bin/sh
# SAD Linux —— 简版 fastfetch（14 字段，和 17 行 logo 齐平）
exec fastfetch --config "${HOME:-/root}/.config/fastfetch/config-lite.jsonc" "$@"
WRAP
    chmod 0755 "$BIN/sad-fetch" "$BIN/sad-fetch-lite"
    say "✓ $BIN/sad-fetch-fields.sh"
    say "✓ $BIN/sad-fetch（全版 22 字段）"
    say "✓ $BIN/sad-fetch-lite（简版 14 字段）"

    echo "== 2/5 logo 与配置 =="
    install -d -m 0755 "$FF_DIR"
    install -m 0644 "$SRC/sad.txt"       "$FF_DIR/sad.txt"
    install -m 0644 "$SRC/sad-plain.txt" "$FF_DIR/sad-plain.txt"
    install -m 0644 "$SRC/config.jsonc"      "$FF_DIR/config.jsonc"
    install -m 0644 "$SRC/config-lite.jsonc" "$FF_DIR/config-lite.jsonc"
    say "✓ $FF_DIR/{sad.txt,sad-plain.txt,config.jsonc,config-lite.jsonc}"

    echo "== 3/5 配置里的 logo 路径指向目标用户 =="
    # config.jsonc 默认写 /root/.config/fastfetch/sad.txt；装给别的用户要改路径
    if [ "$HOME_DIR" != "/root" ]; then
        sed -i "s|/root/.config/fastfetch/sad.txt|$FF_DIR/sad.txt|" \
            "$FF_DIR/config.jsonc" "$FF_DIR/config-lite.jsonc"
        say "✓ logo 路径 → $FF_DIR/sad.txt（两个配置都改了）"
    else
        say "✓ logo 路径已是 /root/... （无需改）"
    fi

    echo "== 4/5 .bashrc 钩子 =="
    touch "$BASHRC"
    if grep -qF "$BEGIN_MARK" "$BASHRC" 2>/dev/null; then
        say "✓ 已有钩子，跳过（先 --uninstall 再装可更新）"
    else
        { echo ""; cat "$SRC/bashrc-snippet.sh"; } >> "$BASHRC"
        say "✓ 已追加到 $BASHRC"
    fi

    echo "== 5/5 hostname =="
    if [ "$SET_HOSTNAME" = "1" ]; then
        OLD=$(hostname)
        hostnamectl set-hostname sad
        if grep -qE '^127\.0\.1\.1[[:space:]]' /etc/hosts; then
            sed -i -E 's|^127\.0\.1\.1.*|127.0.1.1\tsad|' /etc/hosts
        else
            printf '127.0.1.1\tsad\n' >> /etc/hosts
        fi
        say "✓ hostname: $OLD → sad（/etc/hosts 已同步）"
    else
        say "保持 hostname=$(hostname)（要显示 root@sad 请加 --hostname）"
    fi

    echo
    echo "== 完成 =="
    echo "  新开一个终端 → 简版（14 字段，和 logo 齐平）"
    echo "  sad-fetch      → 全版（22 字段）"
    echo "  sad-fetch-lite → 简版"
    echo "  临时关掉这一次：  SAD_NO_FETCH=1 bash"
    echo "  摘掉全部：        $0 --uninstall"
}

case "$ACTION" in
    check)     do_check ;;
    uninstall) do_uninstall ;;
    install)   do_install ;;
esac
