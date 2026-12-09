#!/bin/bash
# 单次受控实验: exp.sh <label> [KEY=VAL ...]
# 成功判据: 日志出现 "Stage 1-4 COMPLETE" 且 /dev/wwan0qmi0 存在
LBL=$1; shift
systemctl stop g9209-modem.service 2>/dev/null
sleep 1
dmesg -C 2>/dev/null
T0=$(date +%s%N)
env "$@" timeout -s TERM ${PROBE_TIMEOUT:-45} /usr/bin/python3 /usr/local/bin/g9209-modem-bringup.py \
    --stage full --hard-reset --hold-secs 0 > /root/probe/$LBL.log 2>&1
RC=$?
T1=$(date +%s%N)
QMI=$([ -e /dev/wwan0qmi0 ] && echo present || echo absent)
echo "=== $LBL : rc=$RC ms=$(( (T1-T0)/1000000 )) QMI=$QMI"
echo "    COMPLETE_hits=$(grep -c "Stage 1-4 COMPLETE" /root/probe/$LBL.log)"
grep -E "ERROR|Serving id=8|END_IMAGE_TX id=8|END_IMAGE_TX id=6|patch|COMPLETE|AMSS booted" /root/probe/$LBL.log | head -14 | sed "s/^/    /"
