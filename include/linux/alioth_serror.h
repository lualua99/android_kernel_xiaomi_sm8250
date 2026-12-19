/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_ALIOTH_SERROR_H
#define _LINUX_ALIOTH_SERROR_H

/*
 * The reboot investigation needs the SError ESR/FAR to identify which
 * hardware block faulted at ~31.6 s.  panic() calls kmsg_dump() with
 * IRQs off and the other CPUs stopped, and the minidump writer is long
 * gone, so the panic text cannot reach the partition.  Capture the two
 * values in arm64_serror_panic() into globals that the panic dumper
 * copies into the SDAM panic record (ver=15), which survives PS_HOLD.
 */
#ifdef CONFIG_ALIOTH_BOOTLOG
void alioth_serror_note(unsigned long esr, unsigned long far);
#else
static inline void alioth_serror_note(unsigned long esr, unsigned long far) { }
#endif

#endif /* _LINUX_ALIOTH_SERROR_H */
