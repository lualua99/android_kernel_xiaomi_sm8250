/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __ASM_ALIOTH_DTB_H
#define __ASM_ALIOTH_DTB_H

#ifdef CONFIG_ALIOTH_BUILTIN_DTB
/*
 * Assemble the device tree the kernel should boot from: the tree built into
 * the image, with /memory and /chosen taken from the tree the bootloader
 * passed.  Returns the blob to scan, or NULL to keep using the bootloader's
 * tree unchanged.
 */
void *alioth_dt_assemble(const void *bootloader_fdt);
#else
static inline void *alioth_dt_assemble(const void *bootloader_fdt)
{
	return NULL;
}
#endif

#endif /* __ASM_ALIOTH_DTB_H */
