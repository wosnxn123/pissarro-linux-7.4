// SPDX-License-Identifier: GPL-2.0-only
/* The MT6877 zmc-default pool is movable RAM, not a permanent carveout. */
#include <linux/align.h>
#include <linux/cma.h>
#include <linux/init.h>
#include <linux/memblock.h>
#include <linux/minmax.h>
#include <linux/of_fdt.h>
#include <linux/of_reserved_mem.h>
#include <linux/overflow.h>
#include <linux/sizes.h>
#include <linux/unaligned.h>

static bool __init feature_size(int node, const char *name, u64 *bytes)
{
	int len;
	const void *prop = of_get_flat_dt_prop(node, name, &len);

	if (!prop || len != sizeof(*bytes))
		return false;
	*bytes = get_unaligned_be64(prop);
	return true;
}

/* Rely's ssmr_internal.h: Pissarro enables SVP, WFD, 2D face and PROT.
 * The video and face scenarios are mutually exclusive; both use PROT.
 * Other properties in the common SoC tree do not enable more features.
 */
static u64 __init mt6877_ssmr_size(phys_addr_t limit)
{
	u64 svp, wfd, face, prot, video, size;
	int node;

	node = of_get_flat_dt_subnode_by_name(of_get_flat_dt_root(), "memory-ssmr-features");
	if (node < 0 || !of_flat_dt_is_compatible(node, "mediatek,memory-ssmr-features") ||
	    !feature_size(node, "svp-region-based-size", &svp) ||
	    !feature_size(node, "wfd-size", &wfd) ||
	    !feature_size(node, "2d_fr-size", &face) ||
	    !feature_size(node, "prot-region-based-size", &prot) ||
	    check_add_overflow(svp, wfd, &video) ||
	    check_add_overflow(max(video, face), prot, &size) || size > limit)
		return 0;

	return ALIGN(size, SZ_16M);
}

static int __init mt6877_zmc_init(unsigned long node, struct reserved_mem *rmem)
{
	struct cma *area;
	phys_addr_t size, prefix;
	int err;

	/* Only memory allocated by Linux for this boot may enter the buddy.
	 * -ENODEV leaves any fixed LK or no-map reservation intact.
	 */
	if (!of_get_flat_dt_prop(node, "reusable", NULL) ||
	    of_get_flat_dt_prop(node, "no-map", NULL) ||
	    of_get_flat_dt_prop(node, "reg", NULL) ||
	    !IS_ALIGNED(rmem->base | rmem->size, SZ_16M))
		return -ENODEV;

	/* single_cma.c carves the largest scenario from the high end of the
	 * placement window. Never release anything for an invalid description.
	 */
	size = mt6877_ssmr_size(rmem->size);
	if (!size) {
		pr_err("MT6877: invalid SSMR sizes, keeping %s reserved\n", rmem->name);
		return -ENODEV;
	}
	prefix = rmem->size - size;
	err = cma_init_reserved_mem(rmem->base + prefix, size, 0, rmem->name, &area);
	if (err) {
		pr_err("MT6877: keeping %s reserved, CMA setup failed: %d\n",
		       rmem->name, err);
		return -ENODEV;
	}
	/* Keep this area private. Do not assign secure ownership or export a
	 * DMA heap. The remainder is ordinary RAM, not a second CMA area.
	 */
	cma_reserve_pages_on_error(area);
	if (prefix && memblock_phys_free(rmem->base, prefix))
		pr_err("MT6877: failed to return %pa bytes of %s\n", &prefix, rmem->name);
	rmem->base += prefix;
	rmem->size = size;
	rmem->priv = area;
	return 0;
}

static const struct reserved_mem_ops mt6877_zmc_ops = {
	.node_init = mt6877_zmc_init,
};
RESERVEDMEM_OF_DECLARE(mt6877_zmc, "mediatek,zone_movable_cma", &mt6877_zmc_ops);
