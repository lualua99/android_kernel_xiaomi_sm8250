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
/* RAS error-record nodes sampled in arm64_serror_panic() (IRQs off, on the
 * faulting CPU).  ERRSELR_EL1 selects a node, ERXSTATUS_EL1 reads its
 * status.  Up to 2 valid nodes are kept; node index is the ERRSELR value
 * and status is the low 32 bits of ERXSTATUS.  Carried to the panic dumper
 * which writes a ver=19 SDAM record (0x9c) that survives PS_HOLD. */
struct alioth_ras_rec {
	u8	nr_nodes;	/* ERRSELR indices probed (0..15) */
	u8	nr_valid;	/* nodes with a valid error status */
	u8	valid_mask;	/* bit i = node i was valid */
	u8	rsvd;
	u32	status[2];	/* low 32 bits of ERXSTATUS for the first 2 valid nodes */
	u8	index[2];	/* ERRSELR index of those nodes */
	u8	rsvd2[2];
};

#ifdef CONFIG_ALIOTH_BOOTLOG
void alioth_serror_note(unsigned long esr, unsigned long far,
			unsigned long pc, unsigned long cpu,
			const char *comm);
void alioth_ras_note(const struct alioth_ras_rec *rec);
#else
static inline void alioth_serror_note(unsigned long esr, unsigned long far,
			unsigned long pc, unsigned long cpu,
			const char *comm) { }
static inline void alioth_ras_note(const struct alioth_ras_rec *rec) { }
#endif

#endif /* _LINUX_ALIOTH_SERROR_H */
