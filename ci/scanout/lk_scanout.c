// SPDX-License-Identifier: GPL-2.0-only
/* Exercise Linux's real MTK short-descriptor tables, not a display emulator. */
#include <linux/module.h>
#include <linux/soc/mediatek/mt6877-scanout.h>

#define BASE 0x70005000ULL
#define SIZE (SZ_16M + SZ_8M + SZ_4M + SZ_2M)
#define END (BASE + SIZE)
#define LIMIT (SZ_4G - SZ_8M)

static int __init lk_scanout_init(void)
{
	struct io_pgtable_cfg cfg = {
		.quirks = IO_PGTABLE_QUIRK_ARM_NS | IO_PGTABLE_QUIRK_NO_PERMS |
			  IO_PGTABLE_QUIRK_ARM_MTK_EXT,
		.ias = 34,
		.oas = 35,
		.pgsize_bitmap = SZ_4K | SZ_64K | SZ_1M | SZ_16M,
		.coherent_walk = true,
	};
	const char name[] = "k16_38_0c_0a_dsc_vdo";
	u8 tag[20 + sizeof(name)] = { [8] = 1 };
	const struct reserved_mem *fb;
	struct io_pgtable_ops *ops;
	int ret;

	memcpy(tag + 20, name, sizeof(name));
	put_unaligned_le64(BASE, tag);
	put_unaligned_le32(SIZE, tag + 16);
	fb = mt6877_scanout_reservation(tag, sizeof(tag), LIMIT);
	if (!fb || fb->base != BASE || fb->size != SIZE ||
	    mt6877_scanout_reservation(tag, sizeof(tag) - 1, LIMIT) ||
	    mt6877_scanout_reservation(tag, sizeof(tag), END - 1))
		return -EINVAL;
	put_unaligned_le32(SIZE - SZ_4K, tag + 16);
	if (mt6877_scanout_reservation(tag, sizeof(tag), LIMIT))
		return -EINVAL;
	put_unaligned_le32(SIZE, tag + 16);
	/* Other reserved memory and reusable pools are not LK scanout. */
	put_unaligned_le64(0x74000000, tag);
	if (mt6877_scanout_reservation(tag, sizeof(tag), LIMIT))
		return -EINVAL;
	put_unaligned_le64(0x76000000, tag);
	if (mt6877_scanout_reservation(tag, sizeof(tag), LIMIT))
		return -EINVAL;
	put_unaligned_le64(BASE + SZ_4G, tag);
	if (mt6877_scanout_reservation(tag, sizeof(tag), LIMIT))
		return -EINVAL;

	ops = alloc_io_pgtable_ops(ARM_V7S, &cfg, NULL);
	if (!ops)
		return -ENOMEM;
	ret = mt6877_map_scanout(ops, fb);
	if (ret)
		goto out;
	if (ops->iova_to_phys(ops, BASE - 1) || ops->iova_to_phys(ops, END) ||
	    ops->iova_to_phys(ops, END - 1) != END - 1)
		ret = -ERANGE;
	for (u64 addr = BASE; addr < END; addr += SZ_4K) {
		if (ops->iova_to_phys(ops, addr) != addr) {
			ret = -EFAULT;
			break;
		}
	}
out:
	free_io_pgtable_ops(ops);
	if (!ret)
		pr_info("PASS: LK framebuffer ownership and MTK ARM_V7S translations\n");
	return ret;
}
module_init(lk_scanout_init);
MODULE_LICENSE("GPL");
