#!/usr/bin/env bash
# track-reset.sh <windows image> [timeout_s]
#
# Presence is checked three ways: fastboot (fast), adb (fast) and, when both
# say nothing, a Windows PnP query for USB\VID_18D1 (slow but immune to
# fastboot.exe timeouts).  Two-sample confirmation is kept so the leftover
# fastboot session right after 'fastboot boot' cannot be mistaken for a reset.
set -u
IMG=${1:?usage: track-reset.sh <image> [timeout_s]}
TIMEOUT=${2:-150}
F=/mnt/d/UotanToolbox/Bin/platform-tools/fastboot.exe
A=/mnt/d/UotanToolbox/Bin/platform-tools/adb.exe

t0=$(date +%s%N)
ms() { echo $(( ($(date +%s%N) - t0) / 1000000 )); }

pnp_present() {
  timeout 25 powershell.exe -NoProfile -Command "Get-PnpDevice -PresentOnly | Where-Object { \$_.InstanceId -like 'USB\\VID_18D1*' } | Measure-Object | Select-Object -ExpandProperty Count" 2>/dev/null | tr -d '\r' | grep -q '^[1-9]' && echo 1 || echo 0
}
fb() { timeout 10 $F devices 2>/dev/null | grep -q . && echo 1 || echo 0; }
ad() { timeout 5 $A devices 2>/dev/null | tr -d '\r' | grep -qE '^[0-9a-fA-F]+[[:space:]]+(device|recovery)$' && echo 1 || echo 0; }

$F boot "$IMG" >/dev/null 2>&1 || { echo "fastboot boot FAILED"; exit 1; }
echo "$(ms) ms: boot issued"

gone=0; seen=0; booted=0; n=0
while :; do
  now=$(ms)
  [ "$now" -gt $(( TIMEOUT * 1000 )) ] && { echo "$now ms: TIMEOUT"; break; }
  n=$((n + 1))
  hit=0; how=""
  if [ "$(fb)" = "1" ]; then hit=1; how=fastboot; fi
  if [ "$hit" = "0" ] && [ "$(ad)" = "1" ]; then hit=1; how=adb; fi
  if [ "$hit" = "0" ] && [ $((n % 4)) -eq 0 ] && [ "$(pnp_present)" = "1" ]; then hit=1; how=usb-pnp; fi
  if [ "$hit" = "0" ]; then
    gone=$((gone + 1)); seen=0
    if [ "$gone" -ge 2 ] && [ "$booted" = "0" ]; then booted=1; echo "$(ms) ms: left fastboot (booting)"; fi
  else
    gone=0; seen=$((seen + 1))
    if [ "$booted" = "1" ] && [ "$seen" -ge 2 ]; then
      echo "$now ms: BACK_$how (reset)"; break
    fi
  fi
  sleep 1
done
