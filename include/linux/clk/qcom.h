/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * alioth 6.1: bring-up shim for the vendor kgsl port.  kgsl sets retention
 * flags on the GPU clocks; upstream clk has no clk_set_flags().  Dropping the
 * call only affects power (clocks stay retained), not function.
 */
#ifndef _ALIOTH_CLK_QCOM_SHIM_H
#define _ALIOTH_CLK_QCOM_SHIM_H

#include <linux/clk.h>

enum {
	CLKFLAG_RETAIN_PERIPH,
	CLKFLAG_NORETAIN_PERIPH,
	CLKFLAG_RETAIN_MEM,
	CLKFLAG_NORETAIN_MEM,
	CLKFLAG_PERIPH_OFF_SET,
	CLKFLAG_PERIPH_OFF_CLEAR,
};

static inline int clk_set_flags(struct clk *clk, unsigned long flags)
{
	return 0;
}

#endif
