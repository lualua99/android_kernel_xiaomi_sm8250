/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __LINUX_ALIOTH_PROBE_H
#define __LINUX_ALIOTH_PROBE_H

/*
 * Boot progress probes for the alioth port.  The image carries a gate value
 * ("alioth.probe=NN", two digits) that selects which site resets the machine,
 * so one build can be asked about any single point without rebuilding.  See
 * drivers/soc/qcom/alioth_bootlog.c for the gate itself.
 */
#ifdef CONFIG_ALIOTH_BOOTLOG
extern void alioth_probe_reset(void);
extern void alioth_probe_start(void);
extern void alioth_probe_site(int level);
extern void alioth_stage(int stage);
/* Progress tick for free_initmem()'s page loop (temporary diagnostic). */
extern void alioth_free_tick(unsigned long n, void *addr);

#define ALIOTH_PROBE_START()	alioth_probe_start()
#define ALIOTH_PROBE(n)		alioth_probe_site(n)
/* Paint the whole panel in a stage colour; the last colour reached is where
 * the boot stopped.  Inactive unless the gate is 56. */
#define ALIOTH_STAGE(n)		alioth_stage(n)
#define ALIOTH_FREE_TICK(n, a)	alioth_free_tick(n, a)
#else
#define ALIOTH_PROBE_START()	do { } while (0)
#define ALIOTH_PROBE(n)		do { } while (0)
#define ALIOTH_STAGE(n)		do { } while (0)
#define ALIOTH_FREE_TICK(n, a)	do { } while (0)
#endif

#endif /* __LINUX_ALIOTH_PROBE_H */
