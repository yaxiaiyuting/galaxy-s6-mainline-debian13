#!/bin/bash
# g9209-sim-watch.sh —— 卡热插拔后自动救活 ModemManager
#
# 问题：SIM 在 MM 探测之后才插进来时，MM 会把 modem 标成 failed 并锁存，
#       GNOME「设置」于是显示「无 SIM 卡」；只有 restart ModemManager 才恢复。
# 做法：每 5 秒看一次 QMI 卡状态，只要"有卡 ready"而 MM 还没有可用 modem，
#       就重启 ModemManager（60 秒内最多一次，避免打转）。
set -u
QMI="/dev/wwan0qmi0"
LAST=0
while :; do
  sleep 5
  [ -c "$QMI" ] || continue
  st=$(timeout 12 qmicli -d "$QMI" -p --uim-get-card-status 2>/dev/null)
  case "$st" in
    *"'present'"*) ;;
    *) continue ;;
  esac
  mm=$(timeout 12 mmcli -L 2>/dev/null)
  if [ -n "$mm" ]; then
    mstate=$(timeout 15 mmcli -m any 2>/dev/null | awk -F': ' '/state:/ {print $2; exit}')
    case "$mstate" in
      failed|locked|"") ;;
      *) continue ;;
    esac
  fi
  now=$(date +%s)
  if [ $((now - LAST)) -ge 60 ]; then
    echo "$(date -Is) card present but MM unusable (state='${mstate:-none}') -> restart ModemManager"
    systemctl restart ModemManager
    LAST=$now
  fi
done
