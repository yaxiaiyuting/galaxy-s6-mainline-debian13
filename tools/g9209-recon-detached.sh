#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# g9209-recon-detached.sh —— 在设备端以「瞬时 unit」跑侦察，不依赖 SSH 存活
#
# 背景（实测得到的两条约束）：
#   1) `systemctl stop g9209-modem.service` 之后，本机大概率在数秒内失联
#      （两次实测：21:11 与 21:20:21；前者甚至 SSH 连 TCP 都没建立）。
#      因此整套流程**不能由 SSH 前台驱动** —— SSH 一断，后续步骤全丢。
#   2) PBL 每次上电只发一次 HELLO，内存类取证必须单会话。
#
# 做法：用 `systemd-run` 起一个独立的瞬时 service 跑本脚本，SSH 断掉不影响它；
#       结果全部写进 $OUT，恢复连接后照着读。
#
# 用法（在手机上）：
#   systemd-run --unit=g9209-recon --collect --property=Type=oneshot \
#       /usr/local/bin/g9209-recon-detached.sh
#   # 之后任意时刻看进度：
#   journalctl -u g9209-recon -f
#   ls -l /root/g9209-recon-*/
#
set -u

RECON=/usr/local/bin/g9209-sahara-recon.sh
OUT=/root/g9209-recon-detached-$(date +%Y%m%d-%H%M%S)
mkdir -p "$OUT" || exit 1

exec >>"$OUT/driver.log" 2>&1
echo "==== $(date -Is) 启动 detached 侦察，输出 $OUT ===="

# 自己也算一个 unit：先确认本 unit 不会被 g9209-modem.service 的停止动作带走
echo "cgroup: $(cat /proc/self/cgroup 2>/dev/null)"

# 防睡：本机实测会在 idle 约 1 分钟后 suspend（journal 有 pm_resume/sysmmu_resume，
# /proc/uptime 78s vs idle 371s 即为证据）。mask target 不够，必须用 inhibitor 挡住 logind 的 sleep 请求。
echo "--- inhibitor: $(systemd-inhibit --list 2>/dev/null | grep -c g9209-recon) 条本 unit 记录"
for t in sleep.target suspend.target hibernate.target hybrid-sleep.target; do
	systemctl mask "$t" >/dev/null 2>&1 || true
done
echo "--- suspend targets: $(systemctl is-enabled sleep.target suspend.target 2>&1 | tr '\n' ' ')"

# 把时间戳和 dmesg 基线留下，便于判断是不是内核 hang
dmesg | tail -40 >"$OUT/01-dmesg-before.txt" 2>/dev/null || true

sh "$RECON" "$OUT" || echo "recon rc=$?"

dmesg | tail -120 >"$OUT/02-dmesg-after.txt" 2>/dev/null || true
echo "==== $(date -Is) 结束 ===="
