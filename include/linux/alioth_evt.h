/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_ALIOTH_EVT_H
#define _LINUX_ALIOTH_EVT_H

/*
 * Name the kernel code that runs at a fixed point in the boot.
 *
 * The alioth 6.1 port panics on an asynchronous SError at a constant ~31.6 s
 * after every boot (notes/reboot-investigation.md 3.19.33).  The fault PC of an
 * asynchronous abort is only "whatever that CPU was doing when the error was
 * confirmed", and FAR is IMPLEMENTATION DEFINED rubbish, so neither names the
 * source.  What can name it is the callback that was running at that instant:
 * a timer, an hrtimer, a workqueue function or a threaded IRQ handler.  The
 * hooks below hand those callbacks to alioth_bootlog.c, which prints the first
 * fire of each one inside a narrow boot-time window.
 *
 * alioth_timer_arm() is the other half of the question: a fixed 30 s delay has
 * to be armed somewhere.  A timer armed at least 5 s into the future is printed
 * at arming time with the delay it asked for, so the driver that asks for the
 * long delay is named even before the timer fires.
 */
enum alioth_evt_kind {
	ALIOTH_EVT_TIMER = 0,
	ALIOTH_EVT_HRTIMER,
	ALIOTH_EVT_WORK,
	ALIOTH_EVT_IRQ,
	ALIOTH_EVT_TIMER_ARM,
	ALIOTH_EVT_TASKLET,
};

struct timer_list;

#ifdef CONFIG_ALIOTH_BOOTLOG
void alioth_evt_note(void *fn, unsigned int kind);
void alioth_timer_arm(struct timer_list *timer, void *fn,
		      unsigned long delta_ms);
#else
static inline void alioth_evt_note(void *fn, unsigned int kind) { }
static inline void alioth_timer_arm(struct timer_list *timer, void *fn,
				    unsigned long delta_ms) { }
#endif

#endif /* _LINUX_ALIOTH_EVT_H */
