/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MT6877_SCANOUT_H
#define MT6877_SCANOUT_H

#include <linux/io-pgtable.h>
#include <linux/iommu.h>
#include <linux/of_reserved_mem.h>
#include <linux/sizes.h>
#include <linux/soc/mediatek/mt6877-k16.h>
#include <linux/unaligned.h>

/* LK leaves OVL reading physical addresses. Only preserve the named, fixed
 * mblock when the native boot tag and the kernel's reservation agree. Never
 * use the split properties: Xiaomi's overlay contains a stale physical base.
 */
static inline const struct reserved_mem *
mt6877_scanout_reservation(const u8 *tag, int len, u64 aperture)
{
	const struct reserved_mem *fb = NULL;
	struct device_node *reserved __free(device_node) = NULL;
	u64 base;
	u32 size;

	if (!k16_lk_tag_matches(tag, len, 0) && !k16_lk_tag_matches(tag, len, 1))
		return NULL;
	base = get_unaligned_le64(tag);
	size = get_unaligned_le32(tag + 16);
	/* Rely aligns 1080 x 2400 to 32 pixels. Do not round into a neighbour. */
	if (base < SZ_1G || base >= aperture || size > aperture - base ||
	    !IS_ALIGNED(base | size, SZ_4K) || size < 1088 * 2400 * 4 || size > SZ_32M)
		return NULL;

	reserved = of_find_node_by_path("/reserved-memory");
	if (!reserved)
		return NULL;
	for_each_available_child_of_node_scoped(reserved, node) {
		const struct reserved_mem *r = of_reserved_mem_lookup(node);

		if (!r || r->base >= base + size || r->base + r->size <= base)
			continue;
		if (fb || !of_device_is_compatible(node, "mediatek,framebuffer") ||
		    of_property_count_u32_elems(node, "reg") != 4 ||
		    of_property_present(node, "reusable") || r->ops ||
		    r->base != base || r->size != size)
			return NULL;
		fb = r;
	}
	return fb;
}

/* Called on an empty, unpublished table. The caller discards it on error.
 * No live M4U registers, CPU mapping or userspace framebuffer are needed.
 */
static inline int mt6877_map_scanout(struct io_pgtable_ops *ops,
				      const struct reserved_mem *fb)
{
	size_t mapped = 0;
	int ret;

	ret = ops->map_pages(ops, fb->base, fb->base, SZ_4K, fb->size / SZ_4K,
			     IOMMU_READ, GFP_KERNEL, &mapped);
	if (ret)
		return ret;
	return mapped == fb->size ? 0 : -EIO;
}
#endif
