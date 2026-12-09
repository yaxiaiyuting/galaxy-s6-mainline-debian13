#!/bin/bash
# 在手机上跑：slot1 SIM 重新上电后高频采样 card_state，抓是否曾经 present
qmicli -d /dev/wwan0qmi0 -p --uim-sim-power-off=1 >/dev/null 2>&1
sleep 2
qmicli -d /dev/wwan0qmi0 -p --uim-sim-power-on=1 >/dev/null 2>&1
prev=""
for i in $(seq 1 150); do
  s=$(timeout 3 qmicli -d /dev/wwan0qmi0 -p --uim-get-card-status 2>/dev/null | sed -n "/Slot \[1\]/,/Slot \[2\]/p" | grep -m1 "Card state")
  s=${s#*Card state: }
  if [ "$s" != "$prev" ]; then printf "%s  ->  %s\n" "$(date +%H:%M:%S.%2N)" "$s"; prev="$s"; fi
done
