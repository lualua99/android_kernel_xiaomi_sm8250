/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __LINUX_ALIOTH_PROBE_H
#define __LINUX_ALIOTH_PROBE_H

#include <linux/types.h>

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
extern void alioth_free_tick(unsigned long n, void *addr, u64 phys);
/* Gate 48: same dump threads as 49, but leave the init pages unpoisoned. */
extern bool alioth_skip_init_poison(void);
/* Gate 46: poison the init pages through the image alias instead of the
 * linear one, and read the linear alias first. */
extern bool alioth_poison_via_image(void);
/* Record the boot time at which the display composer exec'd, so the task
 * dumper can sample relative to it instead of absolute wall-clock seconds
 * (userland start shifts by ~90s depending on how long /data fsck takes). */
extern void alioth_note_exec(const char *file, int pid);

#define ALIOTH_PROBE_START()	alioth_probe_start()
#define ALIOTH_PROBE(n)		alioth_probe_site(n)
/* Paint the whole panel in a stage colour; the last colour reached is where
 * the boot stopped.  Inactive unless the gate is 56. */
#define ALIOTH_STAGE(n)		alioth_stage(n)
#define ALIOTH_FREE_TICK(n, a, p)	alioth_free_tick(n, a, p)
#define ALIOTH_SKIP_POISON()	alioth_skip_init_poison()
#define ALIOTH_POISON_VIA_IMAGE()	alioth_poison_via_image()
#define ALIOTH_NOTE_EXEC(f, p)		alioth_note_exec(f, p)
#else
#define ALIOTH_PROBE_START()	do { } while (0)
#define ALIOTH_PROBE(n)		do { } while (0)
#define ALIOTH_STAGE(n)		do { } while (0)
#define ALIOTH_FREE_TICK(n, a, p)	do { } while (0)
#define ALIOTH_SKIP_POISON()		false
#define ALIOTH_POISON_VIA_IMAGE()	false
#define ALIOTH_NOTE_EXEC(f, p)		do { } while (0)
#endif

#endif /* __LINUX_ALIOTH_PROBE_H */
