#!/usr/bin/env bash
# track-reset.sh <windows boot image path> [timeout_s]
#
# Boots the image and measures when the device leaves fastboot and when it
# comes back, sampling every ~250 ms (each fastboot.exe call adds ~0.2 s).
#
# Two-sample confirmation on purpose (pitfalls 7.40): right after
# "fastboot boot" returns, "fastboot devices" can still print the session's
# left-over entry, so a single sighting proves nothing.
set -u
IMG=${1:?usage: track-reset.sh <image> [timeout_s]}
TIMEOUT=${2:-150}
F=/mnt/d/UotanToolbox/Bin/platform-tools/fastboot.exe

t0=$(date +%s%N)
ms() { echo $(( ($(date +%s%N) - t0) / 1000000 )); }
sample() { timeout 3 $F devices 2>/dev/null | grep -q . && echo 1 || echo 0; }

$F boot "$IMG" >/dev/null 2>&1 || { echo "fastboot boot FAILED"; exit 1; }
echo "$(ms) ms: boot issued"

gone=0; seen=0; booted=0; back=0; lastmark=0
while :; do
    now=$(ms)
    if [ "$now" -gt $(( TIMEOUT * 1000 )) ]; then break; fi
    s=$(sample)
    if [ "$s" = "0" ]; then
        gone=$((gone + 1)); seen=0
        if [ "$gone" -ge 2 ] && [ "$booted" = "0" ]; then
            booted=1
            echo "$(ms) ms: left fastboot (booting)"
        fi
    else
        gone=0; seen=$((seen + 1))
        if [ "$booted" = "1" ] && [ "$seen" -ge 2 ] && [ "$back" = "0" ]; then
            back=1
            echo "$now ms: back in fastboot (RESET)"
            break
        fi
    fi
    if [ "$booted" = "1" ] && [ $(( now - lastmark )) -ge 10000 ]; then
        echo "$now ms: still booted"; lastmark=$now
    fi
    sleep 0.25
done
if [ "$back" = "0" ]; then echo "$(ms) ms: TIMEOUT, never returned to fastboot"; fi
