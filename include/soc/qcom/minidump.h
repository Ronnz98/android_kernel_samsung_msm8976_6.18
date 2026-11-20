/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Compatibility header for the downstream msm-5.10 KGSL driver: minidump is
 * not supported, so everything is a stub (msm_minidump_enabled() == false
 * makes kgsl_add_to_minidump() return early).
 */
#ifndef __KGSL_COMPAT_MINIDUMP_H
#define __KGSL_COMPAT_MINIDUMP_H

#include <linux/types.h>

#define MAX_NAME_LENGTH		12

struct md_region {
	char	name[MAX_NAME_LENGTH];
	u32	id;
	u64	virt_addr;
	u64	phys_addr;
	u64	size;
};

static inline int msm_minidump_add_region(const struct md_region *entry)
{
	return 0;
}

static inline int msm_minidump_remove_region(const struct md_region *entry)
{
	return 0;
}

static inline bool msm_minidump_enabled(void)
{
	return false;
}

static inline struct md_region *md_get_region(char *name)
{
	return NULL;
}

#include <linux/errno.h>
#include <linux/notifier.h>

#define MAX_OWNER_STRING	32

struct va_md_entry {
	unsigned long vaddr;
	unsigned char owner[MAX_OWNER_STRING];
	unsigned int size;
	void (*cb)(void *dst, unsigned long size);
};

static inline bool qcom_va_md_enabled(void)
{
	return false;
}

static inline int qcom_va_md_register(const char *name, struct notifier_block *nb)
{
	return -ENODEV;
}

static inline int qcom_va_md_unregister(const char *name, struct notifier_block *nb)
{
	return -ENODEV;
}

static inline int qcom_va_md_add_region(struct va_md_entry *entry)
{
	return -ENODEV;
}

#endif /* __KGSL_COMPAT_MINIDUMP_H */
