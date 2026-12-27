/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_ASHMEM_MMAP_H
#define _LINUX_ASHMEM_MMAP_H

#include <linux/mm_types.h>

int ashmem_check_mmap(struct file *file, vma_flags_t *flags);

#endif
