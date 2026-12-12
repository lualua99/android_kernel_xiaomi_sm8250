#!/usr/bin/env bash
# pull-dump.sh <name> [dump dir]
#
# One round's tail end, in one command: the device is already sitting in
# fastboot after the crash, so boot TWRP, wait for its adbd, pull the whole
# readable window *plus* the 64-slot write ladder (5184 blocks = 20 MiB + 256 KiB) and
# print the three things worth looking at first.
#
#   <name>       output file name, e.g. md_g49_6bebd8d87fb9_opt1400
#   [dump dir]   default /mnt/d/tmp (fastboot.exe cannot read a WSL path)
#
# Nothing here flashes anything: TWRP is booted over fastboot, boot_a keeps
# whatever it had (stock 4.19), so a power cut is harmless.
#
# Environment (all optional):
#   ALIOTH_TWRP      TWRP image, Windows path
#   ALIOTH_FASTBOOT  fastboot.exe
#   ALIOTH_ADB       adb.exe
set -u

NAME=${1:-}
DIR=${2:-/mnt/d/tmp}
FH=${ALIOTH_FASTBOOT:-/mnt/d/UotanToolbox/Bin/platform-tools/fastboot.exe}
ADB=${ALIOTH_ADB:-/mnt/d/UotanToolbox/Bin/platform-tools/adb.exe}
TWRP=${ALIOTH_TWRP:-'D:\[BOOT]3.7.0_12-RedmiK40-POCOF3-Mi11X_v7.9_A13-alioth-skkk.img'}
K_DIR=$(cd -- "$(dirname -- "$0")" && pwd)
OUT=$DIR/$NAME.bin

[ -n "$NAME" ] || { echo "usage: pull-dump.sh <name> [dir]" >&2; exit 2; }

if ! timeout 20 "$FH" devices 2>/dev/null | grep -q fastboot; then
	echo "not in fastboot -- let the run finish first" >&2
	exit 3
fi

echo "== booting TWRP =="
timeout 120 "$FH" boot "$TWRP" >/dev/null 2>&1 || {
	echo "TWRP did not start" >&2; exit 4; }

for _ in $(seq 1 24); do
	sleep 5
	STATE=$(timeout 15 "$ADB" devices 2>/dev/null | awk 'NR > 1 { print $2; exit }')
	[ -n "${STATE:-}" ] && break
done
[ -n "${STATE:-}" ] || { echo "TWRP adbd never came up" >&2; exit 5; }
echo "== adb: $STATE =="

# 5184 blocks, not 5120: the ladder lives after the 20 MiB window, and without
# it section 4b of reset-report.py is empty (round.sh prints the same size).
timeout 300 "$ADB" exec-out \
	"dd if=/dev/block/by-name/minidump bs=4096 count=5184 2>/dev/null" \
	> "$OUT" 2>/dev/null
echo "== pulled $OUT ($(stat -c%s "$OUT") bytes) =="

head -1 "$OUT" | tr -d '\000'
strings -a "$OUT" | grep -m1 'Linux version' | cut -c1-100

python3 "$K_DIR/reset-report.py" "$OUT" | sed -n '/4b write ladder/,$p' | head -30
