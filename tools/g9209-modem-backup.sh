#!/usr/bin/env bash
# Stage 0: Strictly READ-ONLY backup of SM-G9209 modem/calibration partitions.
# NEVER writes to RADIO, EFS, m9kefs1/2/3, BOOTLOADER, PIT, or PARAM.
set -euo pipefail

PHONE_HOST="${1:-root@192.168.5.34}"
STAMP="$(date +%Y%m%d-%H%M%S)"
OUT_DIR="/home/duanjb666/g9209-mainline-port/backups/modem-${STAMP}"
mkdir -p "${OUT_DIR}"

echo "[*] Stage 0 read-only modem partition backup -> ${OUT_DIR}"
echo "[*] Target host: ${PHONE_HOST}"

ssh -o ConnectTimeout=8 "${PHONE_HOST}" '
  set -euo pipefail
  echo "=== /dev/block/by-name ==="
  ls -la /dev/disk/by-partlabel/ 2>/dev/null || ls -la /dev/block/by-name/ 2>/dev/null || true
' | tee "${OUT_DIR}/partitions.txt"

PART_NAMES=(RADIO EFS m9kefs1 m9kefs2 m9kefs3 PARAM)
for part in "${PART_NAMES[@]}"; do
  echo "[*] Dumping ${part} (read-only)..."
  if ssh -o ConnectTimeout=8 "${PHONE_HOST}" "
    DEV=\$(readlink -f /dev/disk/by-partlabel/${part} 2>/dev/null || readlink -f /dev/block/by-name/${part} 2>/dev/null || true)
    if [ -n \"\${DEV}\" ] && [ -b \"\${DEV}\" ]; then
      dd if=\"\${DEV}\" bs=1M status=none
    else
      exit 44
    fi
  " > "${OUT_DIR}/${part}.img"; then
    sha256sum "${OUT_DIR}/${part}.img" | tee -a "${OUT_DIR}/SHA256SUMS"
  else
    rm -f "${OUT_DIR}/${part}.img"
    echo "[!] Skipped ${part} (not found or unreadable)"
  fi
done

echo "[*] Done. Backups and SHA256SUMS saved in ${OUT_DIR}"
