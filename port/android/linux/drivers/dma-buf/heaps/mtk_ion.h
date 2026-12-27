/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MTK_ION_SYSTEM_H
#define _MTK_ION_SYSTEM_H

#include <linux/types.h>

struct dma_buf *ion_system_alloc(size_t len, bool cached);
bool ion_system_buffer(struct dma_buf *buf);

#endif
