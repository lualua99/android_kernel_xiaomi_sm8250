#!/usr/bin/env bash
# track-reset.sh <windows boot image path> [timeout_s]
#
# Boots the image and reports when the device leaves fastboot and when it
# becomes visible again, sampling every ~250 ms (each fastboot.exe call adds
# ~0.2 s).  The return leg can be either fastboot (the bootloader came back)
# or adb (the flash boot ran Android); both are printed, because the reset
# does not always land in fastboot.
#
# Two-sample confirmation on purpose (pitfalls 7.40): right after
# "fastboot boot" returns, "fastboot devices" can still print the session's
# left-over entry, so a single sighting proves nothing.
set -u
IMG=${1:?usage: track-reset.sh <image> [timeout_s]}
TIMEOUT=${2:-150}
F=/mnt/d/UotanToolbox/Bin/platform-tools/fastboot.exe
A=/mnt/d/UotanToolbox/Bin/platform-tools/adb.exe

t0=$(date +%s%N)
ms() { echo $(( ($(date +%s%N) - t0) / 1000000 )); }
fb() { timeout 3 $F devices 2>/dev/null | grep -q . && echo 1 || echo 0; }
# Match a serial line only: the header "List of devices attached" also
# contains the word "device" and would fire on every sample.
ad() { timeout 3 $A devices 2>/dev/null | grep -qE "^[0-9a-fA-F]+[[:space:]]+(device|recovery)$" && echo 1 || echo 0; }

$F boot "$IMG" >/dev/null 2>&1 || { echo "fastboot boot FAILED"; exit 1; }
echo "$(ms) ms: boot issued"

gone=0; seen=0; booted=0; lastmark=0
while :; do
    now=$(ms)
    if [ "$now" -gt $(( TIMEOUT * 1000 )) ]; then echo "$now ms: TIMEOUT"; break; fi
    if [ "$(fb)" = "1" ]; then
        seen=$((seen + 1)); gone=0
        if [ "$booted" = "1" ] && [ "$seen" -ge 2 ]; then
            echo "$now ms: BACK_FASTBOOT (reset)"
            break
        fi
    elif [ "$(ad)" = "1" ]; then
        echo "$now ms: BACK_ADB (reset, Android booted)"
        break
    else
        gone=$((gone + 1))
        if [ "$gone" -ge 2 ] && [ "$booted" = "0" ]; then
            booted=1; echo "$(ms) ms: left fastboot (booting)"
        fi
        if [ "$booted" = "1" ] && [ $(( now - lastmark )) -ge 15000 ]; then
            echo "$now ms: still booted"; lastmark=$now
        fi
    fi
    sleep 0.25
done
