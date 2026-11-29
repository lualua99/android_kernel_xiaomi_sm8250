#!/bin/bash
#
# alioth (Xiaomi SM8250) kernel build entry -- 6.1 (ACK android14-6.1-lts)
#
# Usage: ./build_kernel.sh <device> [ksu] [miui|aosp]
#   ./build_kernel.sh alioth
#   ./build_kernel.sh alioth ksu
#   ./build_kernel.sh alioth ksu miui
#   ./build_kernel.sh alioth aosp
#
# Stage: M1 (build skeleton). Produces arch/arm64/boot/Image only.
# KernelSU injection, Baseband-guard, MIUI/AOSP DTS patching and AnyKernel3
# packaging are M7 deliverables and are left as explicit TODO branches.

set -euo pipefail

# ==========================================
# Argument parsing (same semantics as 4.19)
# ==========================================
if [ -z "${1:-}" ]; then
    echo "[!] Error: No device specified."
    echo "Usage: $0 <device_name> [ksu] [miui|aosp]"
    exit 1
fi

DEVICE_NAME="$1"
DEFCONFIG="${DEVICE_NAME}_defconfig"
DEFCONFIG_PATH="arch/arm64/configs/${DEFCONFIG}"

if [ ! -f "$DEFCONFIG_PATH" ]; then
    echo "[!] Error: Defconfig not found at $DEFCONFIG_PATH"
    exit 1
fi

ENABLE_KSU=0
TARGET_OS="both"
shift
for arg in "$@"; do
    case "$arg" in
        ksu)  ENABLE_KSU=1 ;;
        miui) TARGET_OS="miui" ;;
        aosp) TARGET_OS="aosp" ;;
        *)    echo "[!] Warning: unknown argument '$arg' ignored." ;;
    esac
done

KERNEL_DIR="$(pwd)"
export ARCH=arm64
export SUBARCH=arm64

# The host environment may inject a LD_LIBRARY_PATH that shadows the
# toolchain's own libstdc++/libxml2; drop it so clang/lld resolve correctly.
unset LD_LIBRARY_PATH

# ==========================================
# Toolchain detection
# ==========================================
find_toolchain() {
    local candidates=(
        "${ALIOTH_CLANG_DIR:-}"
        "$HOME/toolchains/clang-14.0.6"
        "$HOME/toolchains/zyc-clang-16"
        "$HOME/zyc-clang"
    )
    local c
    for c in "${candidates[@]}"; do
        [ -n "$c" ] && [ -x "$c/bin/clang" ] && { echo "$c"; return 0; }
    done
    return 1
}

if ! TOOLCHAIN_DIR="$(find_toolchain)"; then
    echo "[!] No clang toolchain found."
    echo "    Put one at ~/toolchains/clang-14.0.6 (or set ALIOTH_CLANG_DIR)."
    echo "    Expected: <dir>/bin/clang, <dir>/bin/aarch64-linux-gnu-ld"
    exit 1
fi

export PATH="${TOOLCHAIN_DIR}/bin:${PATH}"
echo "[*] Toolchain: ${TOOLCHAIN_DIR}"
clang --version | head -1

CROSS_PREFIX="${TOOLCHAIN_DIR}/bin/aarch64-linux-gnu-"
for t in ld ar nm objcopy objdump strip readelf; do
    [ -x "${CROSS_PREFIX}${t}" ] || { echo "[!] Missing ${CROSS_PREFIX}${t}"; exit 1; }
done

# Prefer lld; fall back to the bundled GNU binutils when lld cannot run
# (e.g. libxml2 ABI mismatch on the host).
LINKER_ARGS=()
if ld.lld --version >/dev/null 2>&1; then
    echo "[*] Linker: ld.lld $(ld.lld --version | head -1)"
    LINKER_ARGS=(LLVM=1 LLVM_IAS=1)
else
    echo "[*] ld.lld unusable on this host, falling back to GNU binutils"
    echo "    ($( ${CROSS_PREFIX}ld --version | head -1 ))"
    LINKER_ARGS=(
        CC=clang
        CLANG_TRIPLE=aarch64-linux-gnu-
        CROSS_COMPILE="${CROSS_PREFIX}"
        LD="${CROSS_PREFIX}ld"
        AR="${CROSS_PREFIX}ar"
        NM="${CROSS_PREFIX}nm"
        OBJCOPY="${CROSS_PREFIX}objcopy"
        OBJDUMP="${CROSS_PREFIX}objdump"
        STRIP="${CROSS_PREFIX}strip"
        READELF="${CROSS_PREFIX}readelf"
        LLVM_IAS=1
    )
fi

# ==========================================
# ccache
# ==========================================
if command -v ccache >/dev/null 2>&1; then
    export CCACHE_DIR="${CCACHE_DIR:-$HOME/.cache/ccache_alioth_6.1}"
    export USE_CCACHE=1
    mkdir -p "$CCACHE_DIR"
    CCACHE_ARGS=(CC="ccache clang" HOSTCC="ccache gcc")
else
    echo "[*] ccache not found, building without it."
    CCACHE_ARGS=(HOSTCC="gcc")
fi

# ==========================================
# Parallelism by available memory
# ==========================================
avail_mb=$(awk '/MemAvailable/ {print int($2/1024)}' /proc/meminfo)
if [ -n "${JOBS:-}" ]; then
    jobs="$JOBS"
else
    # ~1.2G per compiler job, never below 1
    jobs=$(( avail_mb / 1200 ))
    [ "$jobs" -lt 1 ] && jobs=1
    [ "$jobs" -gt "$(nproc)" ] && jobs="$(nproc)"
fi
echo "[*] MemAvailable: ${avail_mb}MB -> -j${jobs}"

# ==========================================
# Stage placeholders (M7)
# ==========================================
if [ "$ENABLE_KSU" -eq 1 ]; then
    echo "[TODO M7] KernelSU: ReSukiSU + SuSFS injection is not implemented yet."
    echo "         Refusing to silently produce a non-KSU image."
    exit 2
fi

# ==========================================
# Build
# ==========================================
build_target() {
    local os_type=$1
    local out_dir="${KERNEL_DIR}/out_${os_type}"

    if [ "$os_type" != "aosp" ]; then
        echo "[TODO M7] ${os_type}: MIUI DTS patches / MIUI-only configs not implemented yet."
        echo "         Building the shared (AOSP-equivalent) kernel only."
    fi

    local opts=(
        -j"${jobs}"
        O="${out_dir}"
        ARCH=arm64
        SUBARCH=arm64
        "${LINKER_ARGS[@]}"
        "${CCACHE_ARGS[@]}"
    )

    echo "==========================================="
    echo " Building ${DEVICE_NAME} (${os_type}) -> ${out_dir}"
    echo "==========================================="

    local t0=$SECONDS
    make "${opts[@]}" "${DEFCONFIG}"
    echo "[time] defconfig: $((SECONDS - t0))s"

    t0=$SECONDS
    make "${opts[@]}" Image 2>&1 | tee "${out_dir}/build.log"
    echo "[time] Image: $((SECONDS - t0))s"

    local image="${out_dir}/arch/arm64/boot/Image"
    [ -f "$image" ] || { echo "[-] ${os_type}: Image not produced"; exit 1; }

    echo "[+] ${os_type}: ${image} ($(du -h "$image" | cut -f1))"
    strings "$image" | grep -m1 -E "^[0-9]+\.[0-9]+\.[0-9]+" || true

    if [ "${WITH_DTBS:-0}" = "1" ]; then
        echo "[*] Building device trees (dtbs)..."
        t0=$SECONDS
        make "${opts[@]}" dtbs 2>&1 | tee -a "${out_dir}/build.log" | tail -5
        echo "[time] dtbs: $((SECONDS - t0))s"

        local dts_dir="${out_dir}/arch/arm64/boot/dts/vendor/qcom"
        for f in kona.dtb alioth-sm8250-overlay.dtbo kona-alioth.dtb; do
            if [ -f "${dts_dir}/${f}" ]; then
                echo "[+] ${os_type}: ${dts_dir}/${f} ($(du -h "${dts_dir}/${f}" | cut -f1))"
            else
                echo "[-] ${os_type}: missing ${f}"
                exit 1
            fi
        done
    fi
}

if [ "$TARGET_OS" == "aosp" ] || [ "$TARGET_OS" == "both" ]; then
    build_target "aosp"
fi
if [ "$TARGET_OS" == "miui" ] || [ "$TARGET_OS" == "both" ]; then
    build_target "miui"
fi

echo "[+] Done. AnyKernel3 packaging is a M7 TODO."
