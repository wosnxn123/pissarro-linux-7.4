// SPDX-License-Identifier: GPL-2.0-only
/* LK image-load status only. Never map MD code/data, reclaim padding, start
 * the baseband or make a success report based on the existence of the DTB.
 * Layouts: Rely drivers/misc/mediatek/ccci_util/ccci_util_lib_{fo.c,main.h}.
 */
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/limits.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/sizes.h>
#include <linux/soc/mediatek/pissarro-boot.h>
#include <linux/sysfs.h>
#include <linux/unaligned.h>

#define LK_LOAD_MD_EN		BIT(0)
#define LK_BAD_MD_ID		BIT(1)
#define LK_NO_MD_LOAD		BIT(2)
#define LK_BAD_INFO		BIT(3)
#define LK_CONFIG_MISMATCH	BIT(4)
#define LK_SHORT_BUFFER		BIT(5)
#define MD1_CHECK_SIZE		512

static unsigned int lk_status __ro_after_init;
static u8 md1_type __ro_after_init;

/* CHECK_HEADER image type, not the runtime RAT index used by the RIL. */
static const char * const md_caps[] = {
	NULL, "2g", "3g", "wg", "tg", "lwg", "ltg", "sglte", "ultg", "ulwg",
	"ulwtg", "ulwcg", "ulwctg", "unlwtg", "unlwctg",
};

/* LK's mblock-%d-%s node names are not stable. Match the owner and require
 * an unambiguous fixed reservation, not a pointer into arbitrary System RAM.
 */
static bool __init md1_reserved(const char *owner, u64 base, u32 size)
{
	struct device_node *pool __free(device_node) = of_find_node_by_path("/reserved-memory");
	bool found = false;

	if (!pool || base < SZ_1G || !size || base > PHYS_ADDR_MAX - size ||
	    !IS_ALIGNED(base, SZ_4K))
		return false;
	for_each_available_child_of_node_scoped(pool, node) {
		const struct reserved_mem *r = of_reserved_mem_lookup(node);

		if (!r || r->base >= base + size || r->base + r->size <= base)
			continue;
		if (found || r->base != base || r->size < size || r->ops ||
		    !of_device_is_compatible(node, owner) ||
		    of_property_count_u32_elems(node, "reg") != 4 ||
		    of_property_present(node, "reusable"))
			return false;
		found = true;
	}
	return found;
}

static bool __init md1_image(const u8 *check, u32 allocated, u32 loaded)
{
	u32 bytes = get_unaligned_le32(check + 172);
	u32 image = get_unaligned_le32(check + 176);
	u32 dsp = get_unaligned_le32(check + 184);
	u32 dsp_size = get_unaligned_le32(check + 188);
	u32 regions = get_unaligned_le32(check + 192);
	u32 end = 0;

	/* The packaged md1rom length is compressed. md1img is LK's unpacked
	 * byte count. Neither is the size of the MD ROM + working RAM area.
	 */
	if (memcmp(check, "CHECK_HEADER", 12) || get_unaligned_le32(check + 12) != 6 ||
	    memcmp(check + 24, "MT6877_", 7) || check[168] != 1 ||
	    get_unaligned_le32(check + 508) != MD1_CHECK_SIZE ||
	    !image || image > loaded || loaded > allocated || image > bytes ||
	    bytes > allocated || dsp > bytes || dsp_size > bytes - dsp ||
	    !regions || regions > 8)
		return false;
	for (u32 i = 0; i < regions; i++) {
		u32 off = get_unaligned_le32(check + 196 + 8 * i);
		u32 size = get_unaligned_le32(check + 200 + 8 * i);

		if (!size || off < end || off > bytes || size > bytes - off)
			return false;
		end = off + size;
	}
	return true;
}

static unsigned int __init md1_tags(const u8 *data, u32 bytes, u32 count)
{
	enum { MD_COUNT, MD_TABLE, MD_CHECK, MD_RAW_SIZE, MD_SHARED, MD_USE_LK, MD_SUPPORT, MD_TAGS };
	static const char * const names[MD_TAGS] = {
		"hdr_count", "hdr_tbl_inf", "md1_chk", "md1img", "smem_layout",
		"opt_using_lk_val", "opt_md1_support",
	};
	const u8 *field[MD_TAGS] = {};
	u32 lengths[MD_TAGS] = {};
	u32 pos = 0, size, off, total;
	const u8 *md, *smem;

	/* _ccci_tag_v2 is a 64-byte name followed by three native LE u32s.
	 * Walk once; unknown records are allowed but cannot escape the pool.
	 */
	if (!count || count > bytes / 76)
		return LK_BAD_INFO;
	for (u32 i = 0; i < count; i++) {
		u32 next;

		if (pos > bytes - 76 || !memchr(data + pos, 0, 64))
			return LK_BAD_INFO;
		off = get_unaligned_le32(data + pos + 64);
		size = get_unaligned_le32(data + pos + 68);
		next = get_unaligned_le32(data + pos + 72);
		if (off > bytes || size > bytes - off || (size && off < pos + 76))
			return LK_BAD_INFO;
		if (i + 1 < count && (next < pos + 76 || next > bytes - 76 ||
				      (size && next < off + size)))
			return LK_BAD_INFO;
		for (int t = 0; t < MD_TAGS; t++) {
			if (strcmp((const char *)data + pos, names[t]))
				continue;
			if (field[t])
				return LK_BAD_INFO;
			field[t] = data + off;
			lengths[t] = size;
			break;
		}
		pos = next;
	}
	/* The shipping board has one MD1 and no separately loaded MD3. */
	if (lengths[MD_COUNT] != 4 || !get_unaligned_le32(field[MD_COUNT]))
		return LK_NO_MD_LOAD;
	if (get_unaligned_le32(field[MD_COUNT]) != 1 || lengths[MD_TABLE] < 24 ||
	    lengths[MD_TABLE] > 96 || lengths[MD_TABLE] % 24)
		return LK_BAD_INFO;
	md = field[MD_TABLE];
	if (md[12])
		return LK_BAD_MD_ID;
	if (md[13])
		return LK_NO_MD_LOAD;
	size = get_unaligned_le32(md + 8);
	if (!md[14] || md[14] >= ARRAY_SIZE(md_caps) ||
	    lengths[MD_CHECK] != MD1_CHECK_SIZE || lengths[MD_RAW_SIZE] != 4 ||
	    (lengths[MD_SHARED] != 36 && lengths[MD_SHARED] != 40) ||
	    get_unaligned_le32(field[MD_CHECK] + 20) != md[14] ||
	    !md1_image(field[MD_CHECK], size, get_unaligned_le32(field[MD_RAW_SIZE])) ||
	    !md1_reserved("mediatek,md1rom", get_unaligned_le64(md), size))
		return LK_BAD_INFO;
	smem = field[MD_SHARED];
	off = get_unaligned_le32(smem + 8);
	size = get_unaligned_le32(smem + 12);
	total = get_unaligned_le32(smem + 32);
	if (!size || off > total || size > total - off ||
	    !md1_reserved("mediatek,ap_md_nc_smem", get_unaligned_le64(smem), total))
		return LK_BAD_INFO;

	/* A signed, positive opt_using_lk_val opts in. Absent or short options
	 * retain the board default (MD1 on). A validated image may still be
	 * disabled by policy: report the capability but not an enabled modem.
	 */
	md1_type = md[14];
	if (lengths[MD_USE_LK] == 4 && (s32)get_unaligned_le32(field[MD_USE_LK]) > 0 &&
	    lengths[MD_SUPPORT] == 4 && (s32)get_unaligned_le32(field[MD_SUPPORT]) <= 0)
		return LK_CONFIG_MISMATCH;
	return 0;
}

static unsigned int __init md1_handoff(const u8 *info, int len)
{
	u32 bytes, version, count;
	u64 base;
	void *data;
	unsigned int error;

	/* _ccci_lk_info_v2 ends with four per-modem error codes. LK may
	 * include four alignment bytes after the last code.
	 */
	if (len != 44 && len != 48)
		return LK_LOAD_MD_EN | LK_BAD_INFO;
	base = get_unaligned_le64(info);
	if (get_unaligned_le32(info + 12) || get_unaligned_le32(info + 28))
		return LK_LOAD_MD_EN | LK_NO_MD_LOAD;
	if (!base)
		return 0;
	bytes = get_unaligned_le32(info + 8);
	version = get_unaligned_le32(info + 16);
	count = get_unaligned_le32(info + 20);
	if (bytes > SZ_64K)
		return LK_LOAD_MD_EN | LK_SHORT_BUFFER;
	if ((version != 2 && version != 3) ||
	    !md1_reserved("mediatek,ccci_tag_mem", base, bytes))
		return LK_LOAD_MD_EN | LK_BAD_INFO;
	data = memremap(base, bytes, MEMREMAP_WB);
	if (!data)
		return LK_LOAD_MD_EN | LK_BAD_INFO;
	error = md1_tags(data, bytes, count);
	memunmap(data);
	return LK_LOAD_MD_EN | error;
}

static ssize_t lk_md_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	if (!lk_status)
		return sysfs_emit(buf, "LK Load MD:[Disabled](0x00000000)\n");
	return sysfs_emit(buf, "LK Load MD:[Enabled](0x%08x)\n%s\n", lk_status,
			  lk_status == LK_LOAD_MD_EN ? "LK load MD success!" : "LK load MD has error:");
}
static struct kobj_attribute lk_md_attr = __ATTR_RO(lk_md);

/* Read-only CCCI configuration ABI consumed by ccci_mdinit. The firmware
 * selection and protocol version do not indicate a running CCIF transport.
 */
static ssize_t version_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "6\n");
}
static struct kobj_attribute version_attr = __ATTR_RO(version);

static ssize_t md_en_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%c-D-D-D-D (1->5)\n", lk_status == LK_LOAD_MD_EN ? 'E' : 'D');
}
static struct kobj_attribute md_en_attr = __ATTR_RO(md_en);

static ssize_t md1_postfix_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	if (!md1_type)
		return -ENODATA;
	return sysfs_emit(buf, "1_%s_n", md_caps[md1_type]);
}
static struct kobj_attribute md1_postfix_attr = __ATTR_RO(md1_postfix);

static ssize_t kcfg_setting_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	bool enabled = lk_status == LK_LOAD_MD_EN;
	bool c2k = md1_type == 11 || md1_type == 12 || md1_type == 14;
	int n;

	n = sysfs_emit(buf, "[modem num]:%d\n[modem en]:%d-0-0-0-0\n"
		       "[MTK_ECCCI_C2K]:%d\n[ccci_drv_ver]:V2\n[MTK_MD_CAP]:%u\n",
		       enabled, enabled, c2k, md1_type);
	return n + sysfs_emit_at(buf, n, "total:%d\n", n);
}
static struct kobj_attribute kcfg_setting_attr = __ATTR_RO(kcfg_setting);

static struct attribute *ccci_attrs[] = {
	&lk_md_attr.attr, &version_attr.attr, &md_en_attr.attr,
	&md1_postfix_attr.attr, &kcfg_setting_attr.attr, NULL,
};
static const struct attribute_group ccci_group = { .attrs = ccci_attrs };

static int __init mt6877_md1_init(void)
{
	struct kobject *ccci;
	int len, err;
	const u8 *info = of_get_property(of_chosen, "ccci,modem_info_v2", &len);

	if (!info || (IS_ENABLED(CONFIG_MT6877_BOOTINFO) && pissarro_ram_only()))
		return 0;
	lk_status = md1_handoff(info, len);
	ccci = kobject_create_and_add("ccci", kernel_kobj);
	if (!ccci)
		return -ENOMEM;
	err = sysfs_create_group(ccci, &ccci_group);
	if (err)
		kobject_put(ccci);
	return err;
}
subsys_initcall(mt6877_md1_init);
