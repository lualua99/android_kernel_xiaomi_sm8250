#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# Build the alioth device tree the kernel boots from.
#
# The bootloader hands us the vendor display binding ("qcom,sde-kms" with 345
# qcom,* properties, "qcom,dsi-ctrl-hw-v2.4", panel as a child of mdss_mdp),
# which the upstream dpu1 stack in this tree cannot bind to.  So we build our
# own tree -- the same kona.dtb + alioth-sm8250-overlay.dtbo pair `make dtbs`
# produces -- and hand that to the OF core instead.  See
# arch/arm64/kernel/alioth_dtb.c for what is kept from the bootloader's tree.
#
# usage: alioth_builtin_dtb.sh <srctree> <out.dtb>

set -eu

srctree=$1
out=$2

# dtc and fdtoverlay are host programs that kbuild builds into the *build*
# tree (scripts_dtc), not into the source tree; with O= they are different
# paths.  kbuild runs recipes from the top of the build tree, so objtree
# defaults to the current directory.  DTC/FDTOVERLAY can be overridden.
objtree=${objtree:-.}
HOSTCC=${HOSTCC:-cc}
DTC=${DTC:-$objtree/scripts/dtc/dtc}
FDTOVERLAY=${FDTOVERLAY:-$objtree/scripts/dtc/fdtoverlay}
HOSTCFLAGS=${HOSTCFLAGS:-}

for tool in "$DTC" "$FDTOVERLAY"; do
	if ! command -v "$tool" >/dev/null 2>&1; then
		echo "alioth: host tool not found: $tool" >&2
		echo "alioth: build it first (make scripts_dtc) or set DTC/FDTOVERLAY=" >&2
		exit 1
	fi
done

dtsdir=$srctree/arch/arm64/boot/dts/vendor/qcom

# The vendor include dir has to be searched first: the vendor DTS reference
# vendor clock/ADC/pinctrl IDs, and upstream include/dt-bindings must not
# shadow them.  -undef -D__DTS__ mirror scripts/Makefile.lib:dtc_cpp_flags.
cppflags="-nostdinc -undef -D__DTS__ -I$dtsdir -I$srctree/vendor/qcom/include \
	-I$srctree/scripts/dtc/include-prefixes"

# Same warning set as DTC_FLAGS in scripts/Makefile.lib.
dtcflags="-b 0 -@ -i$dtsdir -i$srctree/vendor/qcom/include \
	-Wno-interrupt_provider -Wno-unit_address_vs_reg \
	-Wno-avoid_unnecessary_addr_size -Wno-alias_paths \
	-Wno-graph_child_address -Wno-simple_bus_reg -Wno-unique_unit_address"

tmp=$out.tmpdir
rm -rf "$tmp"
mkdir -p "$tmp"
trap 'rm -rf "$tmp"' EXIT

$HOSTCC -E $HOSTCFLAGS $cppflags -x assembler-with-cpp \
	"$dtsdir/kona.dts" -o "$tmp/base.dts"
$DTC -o "$tmp/base.dtb" $dtcflags "$tmp/base.dts"

$HOSTCC -E $HOSTCFLAGS $cppflags -x assembler-with-cpp \
	"$dtsdir/alioth-sm8250-overlay.dts" -o "$tmp/overlay.dts"
$DTC -o "$tmp/overlay.dtbo" $dtcflags "$tmp/overlay.dts"

$FDTOVERLAY -o "$out" -i "$tmp/base.dtb" "$tmp/overlay.dtbo"
