/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Minimal no-op shim for the Qualcomm IPC logging framework.
 *
 * The vendor 4.19 tree carries a full ipc_logging implementation used by many
 * downstream drivers (pci-msm, msm_bus, kgsl, ...) to mirror driver traces into
 * a system-health/ramdump buffer instead of the kernel log.  Upstream 6.1 has
 * no such facility.
 *
 * Alioth port: the PCIe driver only ever calls this through its DBG macros and
 * always guards each call with a NULL check on the context pointer, so handing
 * back NULL from ipc_log_context_create() reduces iplogging to plain pr_debug()
 * output with no behavioural change to the driver's actual logic.  If the
 * ramdump-visible logs are needed later, restore the vendor implementation from
 * alioth-4.19/drivers/soc/qcom/ipc_logging.c as a separate port.
 */
#ifndef __IPC_LOGGING_H
#define __IPC_LOGGING_H

#include <linux/types.h>

/*
 * Hand back a non-NULL sentinel rather than NULL: pci-msm's pcie_init() logs
 * "unable to create IPC log context" at pr_err() level for every root complex
 * when it gets NULL, which would put six bogus error lines in dmesg even though
 * nothing is wrong.  The pointer is never dereferenced -- ipc_log_string() is a
 * no-op below -- so any stable address works.
 */
static const int __ipc_log_noop_ctx;

#define ipc_log_context_create(max_num_pages, mod_name, flags)	\
	((void *)&__ipc_log_noop_ctx)
#define ipc_log_context_destroy(ctxt)		do { } while (0)

#define ipc_log_string(ctxt, fmt, ...)		do { } while (0)
#define ipc_log_string_nocb(ctxt, fmt, ...)	do { } while (0)

#endif /* __IPC_LOGGING_H */
