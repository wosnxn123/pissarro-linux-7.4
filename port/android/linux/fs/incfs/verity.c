// SPDX-License-Identifier: GPL-2.0
/*
 * IncFS integration with Linux 7.4 fs-verity.
 * Based on Android Common fs/incfs/verity.c, Copyright 2020 Google LLC.
 *
 * An APK v4 hash tree can already exist before all blocks are present.
 * Keep IncFS block verification and its disk layout; use the kernel's
 * fs-verity descriptors, signature policy, LSM reporting and digest cache.
 */
#include "../verity/fsverity_private.h"
#include <linux/fs_parser.h>
#include <linux/highmem.h>
#include <linux/mount.h>
#include <linux/xattr.h>

#include "data_mgmt.h"
#include "format.h"
#include "integrity.h"
#include "verity.h"

static_assert(INCFS_MAX_VERITY_SIGNATURE_SIZE == FS_VERITY_MAX_SIGNATURE_SIZE);
static_assert(INCFS_DATA_FILE_BLOCK_SIZE == PAGE_SIZE);

static void init_descriptor(struct fsverity_descriptor *desc, struct data_file *df,
			    size_t sig_size)
{
	memset(desc, 0, sizeof(*desc));
	desc->version = 1;
	desc->hash_algorithm = FS_VERITY_HASH_ALG_SHA256;
	desc->log_blocksize = PAGE_SHIFT;
	desc->data_size = cpu_to_le64(df->df_size);
	desc->sig_size = cpu_to_le32(sig_size);
	memcpy(desc->root_hash, df->df_hash_tree->root_hash, SHA256_DIGEST_SIZE);
}

static int get_descriptor(struct inode *inode, void *buf, size_t size)
{
	struct data_file *df = get_incfs_node(inode)->n_file;
	struct fsverity_descriptor *desc = buf;
	struct incfs_df_verity_signature *vs;
	size_t need;
	int n;

	if (!df || !df->df_hash_tree || !df->df_signature ||
	    (df->df_header_flags & INCFS_FILE_MAPPED) || df->df_size != i_size_read(inode))
		return -EFSCORRUPTED;
	vs = df->df_verity_signature;
	need = struct_size(desc, signature, vs ? vs->size : 0);
	if (!size)
		return need;
	if (size < need)
		return -ERANGE;
	init_descriptor(desc, df, vs ? vs->size : 0);
	if (vs) {
		n = incfs_kread(df->df_backing_file_context, desc->signature,
				vs->size, vs->offset);
		if (n != vs->size)
			return n < 0 ? n : -EIO;
	}
	return need;
}

static struct page *read_tree_page(struct inode *inode, pgoff_t index)
{
	struct data_file *df = get_incfs_node(inode)->n_file;
	struct page *page;
	void *addr;
	int n;

	if (index >= df->df_signature->hash_size / PAGE_SIZE)
		return ERR_PTR(-ERANGE);
	page = alloc_page(GFP_NOFS);
	if (!page)
		return ERR_PTR(-ENOMEM);
	addr = kmap_local_page(page);
	n = incfs_read_merkle_tree_blocks(range(addr, PAGE_SIZE), df, index << PAGE_SHIFT);
	kunmap_local(addr);
	if (n != PAGE_SIZE) {
		put_page(page);
		return ERR_PTR(n < 0 ? n : -EIO);
	}
	return page;
}

const struct fsverity_operations incfs_verity_ops = {
	.get_verity_descriptor = get_descriptor,
	.read_merkle_tree_page = read_tree_page,
};

/* Build bottom up in the reserved backing area. The last digest is the
 * root. No block waits here: without a preinstalled tree the file must be
 * complete. Never hold bc_mutex when taking a data segment read lock. */
static int build_tree(struct file *file, struct mtree *tree, loff_t start)
{
	struct data_file *df = get_incfs_data_file(file);
	struct backing_file_context *bfc = df->df_backing_file_context;
	unsigned int count = df->df_data_block_count;
	u8 digest[SHA256_DIGEST_SIZE];
	u8 *buf __free(kfree) = kmalloc(PAGE_SIZE, GFP_NOFS);
	u8 *tmp __free(kfree) = kmalloc(2 * PAGE_SIZE, GFP_NOFS);
	unsigned int level, i;

	if (!buf || !tmp)
		return -ENOMEM;
	for (level = 0; level <= tree->depth; level++) {
		for (i = 0; i < count; i++) {
			loff_t pos = (loff_t)i << PAGE_SHIFT;
			int n, len = PAGE_SIZE;

			if (fatal_signal_pending(current))
				return -EINTR;
			cond_resched();
			if (!level) {
				len = min_t(loff_t, PAGE_SIZE, df->df_size - pos);
				n = incfs_read_data_file_block(range(buf, len), file, i,
						range(tmp, 2 * PAGE_SIZE), NULL, NULL);
			} else {
				n = incfs_kread(bfc, buf, len, start + pos +
						tree->hash_level_suboffset[level - 1]);
			}
			if (n != len)
				return n < 0 ? n : -EIO;
			memset(buf + len, 0, PAGE_SIZE - len);
			sha256(buf, PAGE_SIZE, digest);
			if (level == tree->depth) {
				memcpy(tree->root_hash, digest, sizeof(digest));
				return 0;
			}
			n = incfs_kwrite(bfc, digest, sizeof(digest), start +
					tree->hash_level_suboffset[level] + i * sizeof(digest));
			if (n != sizeof(digest))
				return n < 0 ? n : -EIO;
		}
		count = DIV_ROUND_UP(count, PAGE_SIZE / sizeof(digest));
	}
	return -EFSCORRUPTED;
}

static int ensure_tree(struct file *file, struct data_file *df)
{
	/* See incfs_parse_signature */
	struct {
		__le32 version;
		__le32 size_of_hash_info_section;
		struct {
			__le32 hash_algorithm;
			u8 log2_blocksize;
			__le32 salt_size;
			__le32 hash_size;
			u8 root_hash[32];
		} __packed hash_section;
		__le32 size_of_signing_info_section;
	} __packed sig = {
		.version = cpu_to_le32(INCFS_SIGNATURE_VERSION),
		.size_of_hash_info_section =
			cpu_to_le32(sizeof(sig.hash_section)),
		.hash_section = {
			.hash_algorithm = cpu_to_le32(INCFS_HASH_TREE_SHA256),
			.log2_blocksize = ilog2(INCFS_DATA_FILE_BLOCK_SIZE),
			.hash_size = cpu_to_le32(SHA256_DIGEST_SIZE),
		},
	};
	struct backing_file_context *bfc = df->df_backing_file_context;
	struct incfs_file_signature pending;
	struct incfs_df_signature *record;
	struct mem_range blob = range((u8 *)&sig, sizeof(sig));
	struct mtree *tree;
	int err;

	if (df->df_hash_tree)
		return 0;
	if (atomic_read(&df->df_data_blocks_written) != df->df_data_block_count)
		return -ENODATA;
	tree = incfs_alloc_mtree(blob, df->df_data_block_count);
	if (IS_ERR(tree))
		return PTR_ERR(tree);
	record = kzalloc(sizeof(*record), GFP_NOFS);
	if (!record) {
		incfs_free_mtree(tree);
		return -ENOMEM;
	}
	mutex_lock(&bfc->bc_mutex);
	err = incfs_write_signature_to_backing_file(bfc, blob,
						    tree->hash_tree_area_size, &pending);
	mutex_unlock(&bfc->bc_mutex);
	if (err)
		goto out;
	record->hash_offset = le64_to_cpu(pending.sg_hash_tree_offset);
	record->hash_size = tree->hash_tree_area_size;
	record->sig_offset = le64_to_cpu(pending.sg_sig_offset);
	record->sig_size = sizeof(sig);
	err = build_tree(file, tree, record->hash_offset);
	if (err)
		goto out;
	memcpy(sig.hash_section.root_hash, tree->root_hash, SHA256_DIGEST_SIZE);
	mutex_lock(&bfc->bc_mutex);
	err = incfs_commit_signature(bfc, &pending, blob);
	mutex_unlock(&bfc->bc_mutex);
	if (err)
		goto out;
	df->df_signature = record;
	smp_store_release(&df->df_hash_tree, tree);
	return 0;
out:
	kfree(record);
	incfs_free_mtree(tree);
	return err;
}

static int persist_verity(struct file *file, struct data_file *df,
			  struct fsverity_descriptor *desc, size_t len)
{
	struct backing_file_context *bfc = df->df_backing_file_context;
	struct incfs_df_verity_signature *vs = NULL;
	loff_t offset;
	int err;

	if (len) {
		vs = kmalloc(sizeof(*vs), GFP_NOFS);
		if (!vs)
			return -ENOMEM;
		mutex_lock(&bfc->bc_mutex);
		err = incfs_write_verity_signature_to_backing_file(bfc,
				range(desc->signature, len), &offset);
		mutex_unlock(&bfc->bc_mutex);
		if (err)
			goto out;
		vs->offset = offset;
		vs->size = len;
	}
	err = vfs_setxattr(&nop_mnt_idmap, bfc->bc_file->f_path.dentry,
			   INCFS_XATTR_VERITY_NAME, NULL, 0, XATTR_CREATE);
	if (err)
		goto out;
	kfree(df->df_verity_signature);
	df->df_verity_signature = vs;
	inode_set_flags(file_inode(file), S_VERITY, S_VERITY);
	return 0;
out:
	kfree(vs);
	return err;
}

int incfs_ioctl_enable_verity(struct file *file, const void __user *uarg)
{
	struct inode *inode = file_inode(file);
	struct data_file *df = get_incfs_data_file(file);
	struct fsverity_enable_arg arg;
	struct fsverity_descriptor *desc __free(kfree) = NULL;
	struct fsverity_info *vi;
	int err;

	if (copy_from_user(&arg, uarg, sizeof(arg)))
		return -EFAULT;
	if (arg.version != 1 || arg.__reserved1 || arg.salt_size ||
	    memchr_inv(arg.__reserved2, 0, sizeof(arg.__reserved2)) ||
	    arg.hash_algorithm != FS_VERITY_HASH_ALG_SHA256 || arg.block_size != PAGE_SIZE)
		return -EINVAL;
	if (arg.sig_size > FS_VERITY_MAX_SIGNATURE_SIZE)
		return -EMSGSIZE;
	if (!df || (df->df_header_flags & INCFS_FILE_MAPPED) || df->df_size != i_size_read(inode))
		return -EINVAL;
	/* IncFS intentionally strips write bits, even for the installer. */
	if (!inode_owner_or_capable(file_mnt_idmap(file), inode))
		return -EPERM;
	if (!(file->f_mode & FMODE_READ))
		return -EBADF;
	desc = kzalloc(struct_size(desc, signature, arg.sig_size), GFP_KERNEL);
	if (!desc)
		return -ENOMEM;
	if (arg.sig_size && copy_from_user(desc->signature, u64_to_user_ptr(arg.sig_ptr), arg.sig_size))
		return -EFAULT;
	err = mnt_want_write_file(file);
	if (err)
		return err;
	err = mutex_lock_interruptible(&df->df_enable_verity);
	if (err)
		goto drop;
	if (IS_VERITY(inode)) {
		err = -EEXIST;
		goto unlock;
	}
	err = ensure_tree(file, df);
	if (err)
		goto unlock;
	init_descriptor(desc, df, arg.sig_size);
	/* Same publication order as fs/verity/enable.c. Neither an invalid
	 * signature nor a missing required one can set the persistent flag. */
	vi = fsverity_create_info(inode, desc);
	if (IS_ERR(vi)) {
		err = PTR_ERR(vi);
		goto unlock;
	}
	err = fsverity_set_info(vi);
	if (err) {
		fsverity_free_info(vi);
		goto unlock;
	}
	err = persist_verity(file, df, desc, arg.sig_size);
	if (err)
		fsverity_remove_info(vi);
	else
		fsverity_report_valid_sig(inode, desc->signature, arg.sig_size);
unlock:
	mutex_unlock(&df->df_enable_verity);
drop:
	mnt_drop_write_file(file);
	return err;
}
