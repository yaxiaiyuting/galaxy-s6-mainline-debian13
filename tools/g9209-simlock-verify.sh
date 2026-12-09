#!/bin/bash
# SM-G9209 网络锁解除 —— 现场验收脚本
# 用法: g9209-simlock-verify.sh [--no-restart] [--tag NAME]
# 只读查询 + 一次可选的重启；不写任何分区。
set -u
HOST=root@192.168.5.34
KEY=~/.ssh/id_ed25519
RESTART=1
TAG=run
while [ $# -gt 0 ]; do
  case "$1" in
    --no-restart) RESTART=0; shift ;;
    --tag) TAG="$2"; shift 2 ;;
    *) echo "unknown arg $1"; exit 2 ;;
  esac
done
OUT=~/g9209-mainline-port/基带-modem/evidence/verify-$TAG-$(date +%Y%m%d-%H%M%S).log
mkdir -p "$(dirname "$OUT")"
dev() { ssh -i "$KEY" -o BatchMode=yes -o StrictHostKeyChecking=no -o ConnectTimeout=8 "$HOST" "$@"; }
say() { echo "$@" | tee -a "$OUT"; }
q() { # qmi <args...> : 单次 QMI 请求（qmi-proxy 会把并发请求合并，这里强制串行）
  dev "timeout 25 qmicli -d /dev/wwan0qmi0 -p $* 2>&1" | tee -a "$OUT"
}

say "===== SM-G9209 SIM-LOCK VERIFY  tag=$TAG  $(date -Is) ====="

if [ "$RESTART" = 1 ]; then
  say "--- [1] restart g9209-modem.service (cold baseband)"
  dev "systemctl restart g9209-modem.service; for i in \$(seq 1 40); do sleep 1; [ -c /dev/wwan0qmi0 ] && break; done; systemctl is-active g9209-modem.service; ls -l /dev/wwan0qmi0 2>&1" | tee -a "$OUT"
  # 给 MHI/QMI 服务就绪留时间（UIM 初始化在基带侧约需 2-6 s）
  dev "for i in \$(seq 1 30); do sleep 1; qmicli -d /dev/wwan0qmi0 -p --uim-get-card-status >/dev/null 2>&1 && break; done; echo uim-ready-after-\$i-s" | tee -a "$OUT"
else
  say "--- [1] restart skipped"
fi

say "--- [2] bringup 日志尾部"
dev "journalctl -u g9209-modem.service -n 25 --no-pager 2>&1 | tail -25" | tee -a "$OUT"

say "--- [3] UIM 卡状态（关键：Slot1 是否还是 error/unknown(10) 或 no-atr-received）"
q --uim-get-card-status

say "--- [4] IMSI / ICCID（判断卡槽里到底是哪张卡）"
q --dms-uim-get-imsi
q --dms-uim-get-iccid

say "--- [5] 设备身份"
q --dms-get-ids
q --dms-get-model
q --dms-get-manufacturer
q --dms-get-revision

say "--- [6] RAT 偏好 + 服务小区 + 信号"
q --nas-get-system-selection-preference
q --nas-get-serving-system
q --nas-get-signal-info
q --nas-get-rf-band-info

say "--- [7] ModemManager 视角"
dev "timeout 30 mmcli -m any 2>&1 | head -60" | tee -a "$OUT"

say "--- [8] 数据面（若有 g9209 连接配置）"
dev "nmcli -t -f NAME,DEVICE,STATE con show --active 2>&1 | head -20" | tee -a "$OUT"

say "===== 结果写入 $OUT ====="
