#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# g9209-sahara-recon.sh —— MDM9635 Sahara 只读侦察一次性编排（在手机本机以 root 跑）
#
# 目标：把「冷启到 PBL -> 只读读取/扫描 -> 恢复服务」这一整套缩成一条命令，
#       且无论中途成败都恢复 g9209-modem.service（唯一的上网/通话路径）。
#
# 硬性约束：
#   * 只读：probe 只发 0x0A/0x0D/0x02/0x0F/EXECUTE，写类命令 exit(9)；
#   * 全程不写 /mnt/radio、不写 /dev/disk/by-partlabel/*、不写内存/flash；
#   * 收尾必须 systemctl start 并校验 Stage 1-4 COMPLETE + /dev/wwan0qmi0。
#
# 用法：
#   /usr/local/bin/g9209-sahara-recon.sh [输出目录]
#   PROBE_TIMEOUT=300 SCAN_STEP=0x10000 SKIP_UNKNOWNID=1 g9209-sahara-recon.sh
#
set -u

PROBE=${PROBE:-/usr/local/bin/g9209-sahara-probe}
BRINGUP=${BRINGUP:-/usr/local/bin/g9209-modem-bringup.py}
SVC=g9209-modem.service
OUT=${1:-/root/g9209-recon-$(date +%Y%m%d-%H%M%S)}
PROBE_TIMEOUT=${PROBE_TIMEOUT:-300}
HS_TIMEOUT=${HS_TIMEOUT:-1000}
SCAN_START=${SCAN_START:-0x0}
SCAN_END=${SCAN_END:-0x100000}
SCAN_STEP=${SCAN_STEP:-0x10000}
SCAN_LEN=${SCAN_LEN:-16}
HOLD_MS=${HOLD_MS:-5000}
SKIP_UNKNOWNID=${SKIP_UNKNOWNID:-0}

mkdir -p "$OUT" || exit 1
echo "==== 输出目录: $OUT ===="

say() { echo "[recon] $*"; }

# ---------- 收尾：恢复服务（trap 保证一定执行） ----------
restore() {
	echo
	echo "===== RESTORE $(date -Is) ====="
	systemctl start "$SVC" || say "systemctl start 失败"
	i=0
	while [ "$i" -lt 90 ]; do
		if systemctl is-active --quiet "$SVC" && [ -e /dev/wwan0qmi0 ]; then
			break
		fi
		sleep 2
		i=$((i + 1))
	done
	{
		echo "--- is-active: $(systemctl is-active "$SVC")"
		echo "--- wwan0qmi0: $(ls -l /dev/wwan0qmi0 2>&1)"
		echo "--- lsusb: $(lsusb 2>/dev/null | grep -i 05c6)"
		echo "--- Stage 判据:"
		journalctl -u "$SVC" -n 80 --no-pager 2>&1 | grep -E "Stage 1-4 COMPLETE|Stage 1 SUCCESS|g9209-sahara exited|ERROR"
	} 2>&1 | tee "$OUT/99-restore.log"
}
trap restore EXIT INT TERM

# ---------- 冷启到 PBL ----------
boot_into_pbl() {
	say "停 $SVC 释放 GPIO 与 HSIC ..."
	systemctl stop "$SVC" >/dev/null 2>&1
	sleep 2
	# 清掉可能残留的 companion（C 版或 Python 版），让 gpioset 独占线路
	pkill -f g9209-hsic-companion >/dev/null 2>&1
	pkill -f g9209-modem-bringup >/dev/null 2>&1
	sleep 1
	say "--- gpio after stop ---"
	gpioget -c gpiochip1 0 2>&1 | head -1
	say "冷启（--hard-reset）..."
	python3 "$BRINGUP" --stage poweron --hard-reset 2>&1 | tee "$OUT/10-poweron-$1.log" | tail -6
	i=0
	while [ "$i" -lt 100 ]; do
		if lsusb 2>/dev/null | grep -qi "05c6:9008"; then
			say "05c6:9008 已枚举（$1）"
			return 0
		fi
		sleep 0.2
		i=$((i + 1))
	done
	say "!! 05c6:9008 未出现（$1）"
	return 1
}

# ---------- 0. 防睡：历史毛病是 GNOME idle suspend 把整机挂死 ----------
ensure_no_suspend() {
	say "确认不会被睡死（这是本机历史上掉线的根因）"
	{
		echo "--- 当前 suspend 状态 ---"
		systemctl is-enabled sleep.target suspend.target hibernate.target hybrid-sleep.target 2>&1
		gsettings get org.gnome.settings-daemon.plugins.power sleep-inactive-ac-timeout 2>&1
		gsettings get org.gnome.settings-daemon.plugins.power sleep-inactive-battery-timeout 2>&1
	} | tee "$OUT/05-suspend-before.log"
	# 硬屏蔽（不依赖 GNOME 会话是否存在）
	for t in sleep.target suspend.target hibernate.target hybrid-sleep.target; do
		systemctl mask "$t" >/dev/null 2>&1 || say "mask $t 失败"
	done
	# 有项目自带脚本就跑一次（gsettings 需要 dbus 会话，失败不致命）
	if [ -x /usr/local/sbin/g9209-no-suspend.sh ]; then
		sh /usr/local/sbin/g9209-no-suspend.sh >>"$OUT/05-suspend-before.log" 2>&1 || true
	elif [ -x /root/g9209-no-suspend.sh ]; then
		sh /root/g9209-no-suspend.sh >>"$OUT/05-suspend-before.log" 2>&1 || true
	fi
	echo "--- mask 后 ---" >>"$OUT/05-suspend-before.log"
	systemctl is-enabled sleep.target suspend.target hibernate.target hybrid-sleep.target >>"$OUT/05-suspend-before.log" 2>&1
	tail -6 "$OUT/05-suspend-before.log"
}

# ---------- 0. 前置状态 ----------
{
	echo "===== PRE-STATE $(date -Is) ====="
	uname -a
	uptime
	echo "svc: $(systemctl is-active "$SVC")"
	lsusb | grep -i 05c6
	ls -l /dev/wwan0qmi0
	journalctl -u "$SVC" -n 15 --no-pager
} 2>&1 | tee "$OUT/00-pre-state.log"

ensure_no_suspend

# ---------- 1. image-tx 模式下不喂镜像，看设备请求了哪些 id ----------
if [ "$SKIP_UNKNOWNID" != "1" ]; then
	if boot_into_pbl "unknownid"; then
		"$PROBE" unknownid --hold-ms "$HOLD_MS" --hs-timeout "$HS_TIMEOUT" \
			--timeout "$PROBE_TIMEOUT" 2>&1 | tee "$OUT/20-unknownid.log"
	fi
fi

# ---------- 2. 身份：HELLO 字段 + EXECUTE 查询 ----------
if boot_into_pbl "identity"; then
	"$PROBE" identity --hs-timeout "$HS_TIMEOUT" --timeout "$PROBE_TIMEOUT" \
		2>&1 | tee "$OUT/30-identity.log"
fi

# ---------- 3. 内存读 / 扫描 / fuse ----------
# PBL 每次上电只发一次 HELLO：所有内存类只读取证必须在同一个会话里做完
if boot_into_pbl "memread"; then
	{
		echo "=== 单会话只读套件：PBL 0x400 / sbl1 装载区 0xF8004000 / SRAM 扫描 / fuse / 64bit 对照 ==="
		"$PROBE" recon-mem --outdir "$OUT" \
			--start "$SCAN_START" --end "$SCAN_END" --step "$SCAN_STEP" --len "$SCAN_LEN" \
			--hs-timeout "$HS_TIMEOUT" --timeout "$PROBE_TIMEOUT"
	} 2>&1 | tee "$OUT/31-35-mem.log"
fi

say "全部阶段结束，进入恢复流程"
