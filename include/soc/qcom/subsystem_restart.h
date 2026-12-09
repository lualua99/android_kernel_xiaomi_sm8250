/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * alioth 6.1: bring-up shim for the vendor kgsl port.  kgsl only uses this for
 * the a6xx/adreno zap shader; that will be moved to qcom_scm pas (upstream
 * adreno does the same).  Reporting -ENODEV makes the failure explicit.
 */
#ifndef _ALIOTH_SUBSYSTEM_RESTART_SHIM_H
#define _ALIOTH_SUBSYSTEM_RESTART_SHIM_H

#include <linux/err.h>

static inline void *subsystem_get(const char *name)
{
	return ERR_PTR(-ENODEV);
}

static inline void subsystem_put(void *handle)
{
}

static inline int subsystem_restart(const char *name)
{
	return -ENODEV;
}

#endif
