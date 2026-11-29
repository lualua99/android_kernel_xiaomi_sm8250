# SPDX-License-Identifier: GPL-2.0
#
# SM8250 (kona) / alioth device trees, ported from the 4.19 alioth tree.
#
# The vendor DTS reference vendor clock/ADC/pinctrl IDs that must match the
# vendor drivers exactly. Those headers live in vendor/qcom/include and are
# searched first here (and only here), so upstream include/dt-bindings is
# never overwritten.

DTC_INCLUDE := $(srctree)/vendor/qcom/include $(DTC_INCLUDE)

dtb-$(CONFIG_MACH_XIAOMI_ALIOTH) += kona.dtb
dtb-$(CONFIG_MACH_XIAOMI_ALIOTH) += alioth-sm8250-overlay.dtbo

# Combined image: 4.19 shipped the overlay separately and let the bootloader
# apply it onto the base dtb. Building the combined dtb here makes the overlay
# references fail the build instead of the device, and gives a flashable dtb.
dtb-$(CONFIG_MACH_XIAOMI_ALIOTH) += kona-alioth.dtb
kona-alioth-dtbs := kona.dtb alioth-sm8250-overlay.dtbo
