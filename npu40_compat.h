/* SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0 */
/* Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc. */

#ifndef _NPU40_COMPAT_H
#define _NPU40_COMPAT_H

#include <linux/device.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/swiotlb.h>
#include <linux/version.h>

static inline struct class *npu40_class_create(const char *name)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
	return class_create(name);
#else
	return class_create(THIS_MODULE, name);
#endif
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 2, 0)
#define NPU40_DEVNODE_CONST const
#else
#define NPU40_DEVNODE_CONST
#endif

static inline void npu40_vm_flags_set(struct vm_area_struct *vma,
				      vm_flags_t flags)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
	vm_flags_set(vma, flags);
#else
	vma->vm_flags |= flags;
#endif
}

static inline size_t npu40_swiotlb_seg_limit(void)
{
#if defined(IO_TLB_SEGSIZE) && defined(IO_TLB_SHIFT)
	return (size_t)IO_TLB_SEGSIZE << IO_TLB_SHIFT;
#else
	return 256UL * 1024UL;
#endif
}

#endif /* _NPU40_COMPAT_H */
