// SPDX-License-Identifier: GPL-2.0-only
/* The MT6877 zmc-default pool is movable RAM, not a permanent carveout. */
#include <linux/cma.h>
#include <linux/init.h>
#include <linux/of_fdt.h>
#include <linux/of_reserved_mem.h>

static int __init mt6877_zmc_init(unsigned long node, struct reserved_mem *rmem)
{
	struct cma *area;
	int err;

	/* Only memory allocated by Linux for this boot may enter the buddy.
	 * -ENODEV leaves any fixed LK or no-map reservation intact.
	 */
	if (!of_get_flat_dt_prop(node, "reusable", NULL) ||
	    of_get_flat_dt_prop(node, "no-map", NULL) ||
	    of_get_flat_dt_prop(node, "reg", NULL))
		return -ENODEV;

	/* Like Rely's single_cma.c, keep this area private. In particular,
	 * don't add it to the DMA heaps or assign any secure ownership.
	 */
	err = cma_init_reserved_mem(rmem->base, rmem->size, 0, rmem->name, &area);
	if (err) {
		pr_err("MT6877: keeping %s reserved, CMA setup failed: %d\n",
		       rmem->name, err);
		return -ENODEV;
	}
	cma_reserve_pages_on_error(area);
	rmem->priv = area;
	return 0;
}

static const struct reserved_mem_ops mt6877_zmc_ops = {
	.node_init = mt6877_zmc_init,
};
RESERVEDMEM_OF_DECLARE(mt6877_zmc, "mediatek,zone_movable_cma", &mt6877_zmc_ops);
