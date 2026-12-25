#!/usr/bin/env bash
# round.sh <Image> <gate> <opt> [grep]
#
# Package one boot image for one (gate, opt) pair and print the exact command
# sequence for that slot.  Nothing here talks to the phone: every fastboot/adb
# line is printed for a human to run, this script never executes them.
#
#   <Image>   arch/arm64/boot/Image from CI (uncompressed, carries the
#             "alioth.probe=", "alioth.grep=" and "alioth.opt=" fields)
#   <gate>    1..2 decimal digits, the probe site (49 = the dump gate)
#   <opt>     1..8 hex digits, the runtime option mask (bit20 = NO_PSHOLD,
#             bit24 = SKIP_LSN)
#             bit0 NO_KGSL, bit1 NO_SPLASH, bit2 KGSL_VERBOSE, bit3 NO_TASKS
#             bit8 HANG_SAMPLE, bit10 HB, bit11 QUIET_CONSOLE, bit12 NO_PAYLOAD
#             bit13 GPU_IOMMU (qsmmuv500 S1 page tables; reclaimed from the
#                   retired SMMU_USFCFG0 A/B; bit14 is free)
#             bit15 CM3_STUB, bit16 NO_PARTITION_IO, bit17 NO_SDAM
#   [grep]    optional comma separated on-screen keyword list
#
# Output image: $ALIOTH_OUT_DIR/boot_g<gate>_<sha>_opt<opt>.img, default
# /mnt/d/tmp.  It has to live under /mnt/d because fastboot.exe cannot read a
# WSL path (see AGENTS 7.4).
#
# Environment (all optional):
#   ALIOTH_TPL       template boot image  (default /mnt/d/tmp/boot_a_stock_real.img)
#   ALIOTH_OUT_DIR   output directory     (default /mnt/d/tmp)
#   ALIOTH_FASTBOOT  fastboot.exe path    (default $F below)
#   ALIOTH_ADB       adb.exe path         (default $A below)
#   ALIOTH_TWRP      TWRP image, Windows path (default $TWRP below)
set -u

K_DIR=$(cd -- "$(dirname -- "$0")" && pwd)
TPL=${ALIOTH_TPL:-/mnt/d/tmp/boot_a_stock_real.img}
OUT_DIR=${ALIOTH_OUT_DIR:-/mnt/d/tmp}
FH=${ALIOTH_FASTBOOT:-/mnt/d/UotanToolbox/Bin/platform-tools/fastboot.exe}
ADB=${ALIOTH_ADB:-/mnt/d/UotanToolbox/Bin/platform-tools/adb.exe}
TWRP=${ALIOTH_TWRP:-'D:\[BOOT]3.7.0_12-RedmiK40-POCOF3-Mi11X_v7.9_A13-alioth-skkk.img'}

usage() {
    # Print the header comment block, without the shebang and without the
    # code below it.
    awk 'NR > 1 && /^#/ { sub(/^# ?/, ""); print; next }
         NR > 1 { exit }' "$0"
    exit 2
}

# /mnt/d/tmp/x.img -> D:\tmp\x.img  (what fastboot.exe understands)
win_path() {
    printf '%s' "$1" | sed -e 's|^/mnt/\([a-z]\)/|\U\1:\\|' -e 's|/|\\|g'
}

case ${1:-} in
-h|--help) awk 'NR > 1 && /^#/ { sub(/^# ?/, ""); print; next } NR > 1 { exit }' \
               "$0"; exit 0 ;;
esac
[ $# -ge 3 ] || usage
IMG=$1
GATE=$2
OPT=$3
GREP=${4:-}

case $GATE in
''|*[!0-9]*) echo "gate must be 1-2 decimal digits, got '$GATE'" >&2; exit 2 ;;
esac
[ ${#GATE} -le 2 ] || { echo "gate must fit in 2 digits, got '$GATE'" >&2; exit 2; }

OPT=${OPT#0x}
OPT=${OPT#0X}
case $OPT in
''|*[!0-9a-fA-F]*) echo "opt must be 1-8 hex digits, got '$OPT'" >&2; exit 2 ;;
esac
[ ${#OPT} -le 8 ] || { echo "opt must fit in 8 hex digits, got '$OPT'" >&2; exit 2; }
# Pad to at least five digits (the historical field width) and keep the
# caller's width up to 8 (bit20 NO_PSHOLD / bit24 SKIP_LSN need 6+).
OPTW=${#OPT}
[ "$OPTW" -lt 5 ] && OPTW=5
OPTN=$(printf "%0${OPTW}x" "$((16#$OPT))")

[ -f "$IMG" ] || { echo "no such Image: $IMG" >&2; exit 2; }
[ -f "$TPL" ] || { echo "no such template boot image: $TPL (set ALIOTH_TPL)" >&2; exit 2; }
mkdir -p -- "$OUT_DIR" || { echo "cannot create $OUT_DIR" >&2; exit 2; }

# Kernel variant string: "Linux version 6.1.193-g<sha>" inside the Image.
# Prefer the one on the version line; fall back to the first g<hex> anywhere,
# and to "x" when the Image carries no variant string at all.
VER_LINE=$(strings -a "$IMG" | grep -m1 'Linux version')
SHA=$(printf '%s' "$VER_LINE" | grep -oE 'g[0-9a-f]{8,}' | head -1 | sed -e 's/^g//')
[ -n "$SHA" ] || SHA=$(strings -a "$IMG" | grep -oE 'g[0-9a-f]{8,}' | head -1 |
    sed -e 's/^g//')
[ -n "$SHA" ] || SHA=x

NAME="boot_g${GATE}_${SHA}_opt${OPTN}.img"
OUT="$OUT_DIR/$NAME"
MD="$OUT_DIR/md_g${GATE}_${SHA}_opt${OPTN}.bin"

echo "# packaging gate=$GATE opt=$OPTN sha=g$SHA grep='$GREP'"
python3 "$K_DIR/pack2.py" "$TPL" "$IMG" none "$GATE" "$OUT" "$GREP" "$OPTN"
rc=$?
if [ $rc -ne 0 ]; then
    cat >&2 <<EOF

pack2 failed (rc=$rc).
  "expected exactly one opt field, found 0" means the kernel side of this
  Image does not have the "alioth.opt=" literal yet (it is added by the
  alioth_probe.h / alioth_bootlog.c change). Pack with 6 arguments and the
  gate/grep fields only, and rerun this script once CI produces an Image that
  carries the field.
EOF
    exit $rc
fi

WIN=$(win_path "$OUT")
TPW=$(win_path "$TPL")

cat <<EOF

# ============================================================================
# round plan: gate=$GATE opt=$OPTN (bit0 NO_KGSL, bit1 NO_SPLASH,
#             bit2 KGSL_VERBOSE, bit3 NO_TASKS, bit8 HANG_SAMPLE,
#             bit10 HB, bit11 QUIET_CONSOLE, bit12 NO_PAYLOAD,
#             bit15 CM3_STUB, bit16 NO_PARTITION_IO, bit17 NO_SDAM)
#             variant g$SHA
#   host image : $OUT
#   fastboot   : $WIN
# ============================================================================
# Everything below is printed, not executed.  Run the lines by hand.

F='$FH'
A='$ADB'
TWRP='$TWRP'

# --- 1. the active slot must be a -------------------------------------------
# Android cannot boot from slot b on this device (super b has no extents).
\$F getvar current-slot

# --- 2. optional: wipe the previous dump so nothing stale survives ----------
# Only if the last round already wrote minidump.  From TWRP:
#   \$F boot "\$TWRP"            # ~30 s to boot TWRP
#   \$A exec-out "dd if=/dev/zero of=/dev/block/by-name/minidump bs=4096 count=5200"
#   \$A reboot bootloader
# Then come back here and flash.

# --- 3. flash boot_a ONLY ---------------------------------------------------
# The DT is built into this Image (AGENTS 8.1), so vendor_boot_a and dtbo_a
# stay stock and must not be touched.  Do not flash boot_b.
\$F flash boot_a '$WIN'
\$F reboot

# --- 3b. flash-free alternative (try this first) ----------------------------
# Sends the image to RAM instead of writing flash: boot_a keeps the stock
# 4.19 image, so MIUI stays available to clean /data between slots and a
# power loss cannot leave a half-written boot_a.  If ABL rejects the image,
# fall back to step 3.
#   \$F boot '$WIN'

# --- 4. wait for the phone to land in fastboot by itself --------------------
# Do NOT power-cycle after 5-10 s: the interesting part is late.  A boot killed
# early leaves a 5 s dump (md_5343: stopped at fsck.f2fs 5.15s).
#   /data clean -> about  20 s to the automatic reboot into fastboot
#   /data dirty -> about 113 s (fsck.f2fs alone can take 90 s)
# If it boots into Android instead, the gate/opt combination did not stall it;
# grab the dump anyway or reflash with gate 49.

# --- 5. dump the oops partition from TWRP -----------------------------------
\$F boot "\$TWRP"          # wait ~30 s for the TWRP UI
\$A exec-out "dd if=/dev/block/by-name/minidump bs=4096 count=5200 2>/dev/null" > $MD
# 5200 * 4096 = 20 MiB + 288 KiB: the 20 MiB window (ALIOTH_DUMP_WINDOW), the
# partition write ladder (64 slots) that starts right after it, the text tail
# (8 slots) and the hang samples (8 slots).
#   [0, 2 MiB)            live slot, rewritten every round (newest snapshot)
#   [2 MiB, 2 + 2n MiB)   beat n, one full 2 MiB kmsg snapshot each
#   [20 MiB, 20 MiB+256K) write ladder, 64 slots (reset-report.py section 4b)
#   [20 MiB+256K, +32K)   text tail, 8 slots (section 0c)
#   [20 MiB+288K, +32K)   hang samples, 8 slots (section 3c)
# count=512 (2 MiB) would return the live slot only, i.e. no history;
# count=5120 stops before the ladder, which then reads as empty.

# --- 6. verdict -------------------------------------------------------------
python3 $K_DIR/verdict.py $MD --expect-sha g$SHA
# First run without --expect-dtb: it prints this round's dtb stamp.  Once you
# have it, add "--expect-dtb <HEX>" so a stale dump is rejected (exit 2)
# instead of being read as this round.

# --- 7. restore the stock boot_a before leaving the bench -------------------
\$F flash boot_a '$TPW'
\$F reboot
EOF
exit 0
