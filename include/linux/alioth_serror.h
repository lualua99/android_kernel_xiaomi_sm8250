/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_ALIOTH_SERROR_H
#define _LINUX_ALIOTH_SERROR_H

/*
 * The reboot investigation needs the SError context to identify which
 * hardware block faulted at ~31.6 s.  panic() calls kmsg_dump() with
 * IRQs off and the other CPUs stopped, and the minidump writer is long
 * gone, so the panic text cannot reach the partition.  Capture the
 * fault context in arm64_serror_panic() into globals that the panic
 * dumper copies into SDAM records, which survive PS_HOLD.
 */
#ifdef CONFIG_ALIOTH_BOOTLOG
void alioth_serror_note(unsigned long esr, unsigned long far,
			unsigned long pc, unsigned long cpu,
			const char *comm);
#else
static inline void alioth_serror_note(unsigned long esr, unsigned long far,
			unsigned long pc, unsigned long cpu,
			const char *comm) { }
#endif

#endif /* _LINUX_ALIOTH_SERROR_H */
