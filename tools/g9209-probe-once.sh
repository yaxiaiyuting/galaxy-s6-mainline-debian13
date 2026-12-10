#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# g9209-probe-once.sh —— 设备端「一次性实验器」：冷启到 PBL → 跑 probe → 恢复服务
#
# 为什么需要它：
#   * `systemctl stop g9209-modem.service` 之后本机没有任何 inhibitor，会在 ~1 分钟内
#     自己 suspend（实测 journal 有 pm_resume / sysmmu_resume，/proc/uptime 78s vs wall 371s），
#     SSH 因此必断 —— 整套动作必须由**设备端独立 unit**驱动，不能靠 SSH 前台；
#   * PBL 每次上电只发一次 HELLO，所以每一段 probe 都要自己冷启一次。
#
# 用法（段之间用 --again 分隔；参数里不要带空格）：
#   systemd-run --unit=g9209-once --collect --property=Type=oneshot --property=TimeoutStartSec=300 \
#     /usr/bin/systemd-inhibit --what=idle:sleep:handle-lid-switch --who=g9209-once --why=probe --mode=block \
#     /bin/sh /usr/local/bin/g9209-probe-once.sh identity --again recon-mem --outdir /root/xx
#
set -u

PROBE=${PROBE:-/usr/local/bin/g9209-sahara-probe}
BRINGUP=${BRINGUP:-/usr/local/bin/g9209-modem-bringup.py}
SVC=g9209-modem.service
OUT=${ONCE_OUT:-/root/g9209-once-$(date +%Y%m%d-%H%M%S)}
mkdir -p "$OUT" || exit 1
exec >>"$OUT/log" 2>&1

restore() {
	echo "--- restore $(date -Is) ---"
	systemctl start "$SVC" >/dev/null 2>&1 || true
	i=0
	while [ "$i" -lt 90 ]; do
		if systemctl is-active --quiet "$SVC" && [ -e /dev/wwan0qmi0 ]; then
			break
		fi
		sleep 2
		i=$((i + 1))
	done
	{
		echo "is-active: $(systemctl is-active "$SVC")"
		echo "wwan0qmi0: $(ls -l /dev/wwan0qmi0 2>&1)"
		echo "lsusb: $(lsusb 2>/dev/null | grep -i 05c6)"
		journalctl -u "$SVC" -n 80 --no-pager 2>&1 |
			grep -E "Stage 1-4 COMPLETE|Stage 1 SUCCESS|ERROR" | tail -3
	} | tee "$OUT/99-restore.log"
}
trap restore EXIT INT TERM

cold_boot() {	# cold_boot <label>
	echo "==== cold_boot $1 $(date -Is) ===="
	systemctl stop "$SVC" >/dev/null 2>&1 || true
	sleep 1
	pkill -f g9209-hsic-companion >/dev/null 2>&1 || true
	pkill -f g9209-modem-bringup >/dev/null 2>&1 || true
	sleep 1
	timeout 90 python3 "$BRINGUP" --stage poweron --hard-reset </dev/null 2>&1 | tail -5
	i=0
	while [ "$i" -lt 100 ]; do
		if lsusb 2>/dev/null | grep -qi "05c6:9008"; then
			echo "9008 ok"
			return 0
		fi
		sleep 0.2
		i=$((i + 1))
	done
	echo "!! 9008 未出现"
	return 1
}

# 把参数按 --again 切段，落到文件后逐段执行
: >"$OUT/segments.txt"
for a in "$@"; do
	if [ "$a" = "--again" ]; then
		printf '\n' >>"$OUT/segments.txt"
	else
		printf '%s ' "$a" >>"$OUT/segments.txt"
	fi
done
printf '\n' >>"$OUT/segments.txt"	# 末尾补换行：read 在"无终止换行的最后一行"上会返回非零而漏执行
echo "--- 段清单 ---"
cat -A "$OUT/segments.txt" | head -20

n=1
while IFS= read -r line; do
	[ -z "$line" ] && continue
	echo
	echo "########## segment s$n: $line ##########"
	if cold_boot "s$n"; then
		# shellcheck disable=SC2086
		"$PROBE" $line </dev/null 2>&1
		echo "probe rc=$?"
	else
		echo "跳过 segment s$n（没进 PBL）"
	fi
	n=$((n + 1))
done <"$OUT/segments.txt"

echo "==== all segments done $(date -Is) ===="
