// SPDX-License-Identifier: GPL-2.0-only
/* Pissarro 4.14 handle ABI. Buffer storage and device attachments are DMA-BUF. */
#include <linux/compat.h>
#include <linux/dma-buf.h>
#include <linux/file.h>
#include <linux/hashtable.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/xarray.h>
#include <uapi/linux/ion.h>
#include "mtk_ion.h"

/* IDs, names and priorities from drivers/staging/android/ion/mtk/ion_drv.c. */
#define ION_MM 10
#define ION_CAMERA 12
#define ION_NORMAL_HEAPS (BIT(ION_HEAP_TYPE_SYSTEM) | BIT(ION_MM) | BIT(ION_CAMERA))
#define ION_FLAG_MM_HEAP_INIT_ZERO BIT(16)
#define ION_ALLOWED_FLAGS (ION_FLAG_CACHED | ION_FLAG_CACHED_NEEDS_SYNC | \
			   ION_FLAG_FREE_WITHOUT_DEFER | ION_FLAG_MM_HEAP_INIT_ZERO)

static const struct ion_heap_data heaps[] = {
	{ .name = "ion_mm_heap_for_camera", .type = ION_MM, .heap_id = ION_CAMERA },
	{ .name = "ion_mm_heap", .type = ION_MM, .heap_id = ION_MM },
	{ .name = "ion_system_heap", .type = ION_HEAP_TYPE_SYSTEM,
	  .heap_id = ION_HEAP_TYPE_SYSTEM },
};

struct ion_handle {
	struct hlist_node node;
	struct dma_buf *buf;
	u32 id;
	unsigned int users;
};

struct ion_client {
	struct mutex lock;
	struct xarray handles;
	DECLARE_HASHTABLE(buffers, 6);
};

static int ion_open(struct inode *inode, struct file *file)
{
	struct ion_client *client = kzalloc_obj(*client);

	if (!client)
		return -ENOMEM;
	mutex_init(&client->lock);
	xa_init_flags(&client->handles, XA_FLAGS_ALLOC1);
	file->private_data = client;
	return nonseekable_open(inode, file);
}

static int ion_close(struct inode *inode, struct file *file)
{
	struct ion_client *client = file->private_data;
	struct ion_handle *handle;
	unsigned long id;

	xa_for_each(&client->handles, id, handle) {
		dma_buf_put(handle->buf);
		kfree(handle);
	}
	xa_destroy(&client->handles);
	kfree(client);
	return 0;
}

/* Consume one DMA-BUF reference. Re-imports share the same per-open ID. */
static int ion_publish(struct ion_client *client, struct dma_buf *buf, int __user *id)
{
	struct ion_handle *h;
	int ret;

	if (IS_ERR(buf))
		return PTR_ERR(buf);
	mutex_lock(&client->lock);
	hash_for_each_possible(client->buffers, h, node, (unsigned long)buf) {
		if (h->buf != buf)
			continue;
		ret = h->users == UINT_MAX ? -EOVERFLOW : put_user(h->id, id);
		if (!ret)
			h->users++;
		goto put;
	}
	h = kmalloc_obj(*h);
	if (!h) {
		ret = -ENOMEM;
		goto put;
	}
	h->buf = buf;
	h->users = 1;
	ret = xa_alloc(&client->handles, &h->id, h, XA_LIMIT(1, INT_MAX), GFP_KERNEL);
	if (ret)
		goto free;
	ret = put_user(h->id, id);
	if (ret) {
		xa_erase(&client->handles, h->id);
		goto free;
	}
	hash_add(client->buffers, &h->node, (unsigned long)buf);
	mutex_unlock(&client->lock);
	return 0;
free:
	kfree(h);
put:
	mutex_unlock(&client->lock);
	dma_buf_put(buf);
	return ret;
}

static int ion_free(struct ion_client *client, int id)
{
	struct ion_handle *h;

	mutex_lock(&client->lock);
	h = xa_load(&client->handles, id);
	if (!h || --h->users) {
		mutex_unlock(&client->lock);
		return h ? 0 : -EINVAL;
	}
	xa_erase(&client->handles, id);
	hash_del(&h->node);
	mutex_unlock(&client->lock);
	dma_buf_put(h->buf);
	kfree(h);
	return 0;
}

static struct dma_buf *ion_get(struct ion_client *client, int id)
{
	struct dma_buf *buf = ERR_PTR(-EINVAL);
	struct ion_handle *h;

	mutex_lock(&client->lock);
	h = xa_load(&client->handles, id);
	if (h) {
		buf = h->buf;
		get_dma_buf(buf);
	}
	mutex_unlock(&client->lock);
	return buf;
}

static int ion_alloc(struct ion_client *client, size_t len, size_t align,
		     u32 mask, u32 flags, int __user *id)
{
	/* The vendor C2 audio decoder passes ~0 to request the MM heap. */
	if (mask == U32_MAX)
		mask = BIT(ION_MM);
	if (!len || !PAGE_ALIGN(len) || !mask || (align && !is_power_of_2(align)))
		return -EINVAL;
	/* Never fall back from protected or physically contiguous storage. */
	if ((mask & ~ION_NORMAL_HEAPS) || (flags & ~ION_ALLOWED_FLAGS) || align > PAGE_SIZE)
		return -EOPNOTSUPP;
	if (PAGE_ALIGN(len) >> PAGE_SHIFT > totalram_pages() / 2)
		return -ENOMEM;
	return ion_publish(client, ion_system_alloc(PAGE_ALIGN(len), flags & ION_FLAG_CACHED), id);
}

static int ion_export(struct ion_client *client, struct ion_fd_data __user *data)
{
	struct dma_buf *buf;
	int id, fd;

	if (get_user(id, &data->handle))
		return -EFAULT;
	buf = ion_get(client, id);
	if (IS_ERR(buf))
		return PTR_ERR(buf);
	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0) {
		dma_buf_put(buf);
		return fd;
	}
	if (put_user(fd, &data->fd)) {
		put_unused_fd(fd);
		dma_buf_put(buf);
		return -EFAULT;
	}
	dma_buf_fd_install(buf, fd);
	return 0;
}

static int ion_query(struct ion_heap_query __user *arg)
{
	struct ion_heap_query q;

	if (copy_from_user(&q, arg, sizeof(q)))
		return -EFAULT;
	if (q.reserved0 || q.reserved1 || q.reserved2 || (q.heaps && !q.cnt))
		return -EINVAL;
	q.cnt = q.heaps ? min_t(u32, q.cnt, ARRAY_SIZE(heaps)) : ARRAY_SIZE(heaps);
	if (q.heaps && copy_to_user(u64_to_user_ptr(q.heaps), heaps, q.cnt * sizeof(*heaps)))
		return -EFAULT;
	return put_user(q.cnt, &arg->cnt);
}

/* ION_CMD_SYSTEM / ION_SYS_CACHE_SYNC. Never dereference a supplied VA or PA. */
struct ion_cache_req {
	u32 sys_cmd;
	union { int handle; unsigned long kernel_handle; };
	unsigned long va;
	u32 size, type;
	u64 iova;
};

static int ion_sync(struct ion_client *client, u32 cmd, int id, unsigned long va,
		    u32 size, u32 type)
{
	struct dma_buf *buf;
	int ret;

	if (cmd || type > 2)
		return -EOPNOTSUPP;
	buf = ion_get(client, id);
	if (IS_ERR(buf))
		return PTR_ERR(buf);
	if (size > buf->size)
		ret = -EINVAL;
	else if (va && size && size != buf->size)
		ret = -EOPNOTSUPP;
	else if (type == 1)
		ret = dma_buf_begin_cpu_access(buf, DMA_FROM_DEVICE);
	else {
		ret = dma_buf_end_cpu_access(buf, DMA_BIDIRECTIONAL);
		if (!ret && type == 2)
			ret = dma_buf_begin_cpu_access(buf, DMA_BIDIRECTIONAL);
	}
	dma_buf_put(buf);
	return ret;
}

static long ion_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ion_client *client = file->private_data;
	void __user *p = (void __user *)arg;
	struct ion_fd_data __user *fd_data = p;
	struct ion_allocation_data alloc;
	struct ion_custom_data custom;
	struct ion_cache_req sync;
	struct dma_buf *buf;
	int val, ret;

	switch (cmd) {
	case ION_IOC_HEAP_QUERY:
		return ion_query(p);
	case ION_IOC_ALLOC:
		if (copy_from_user(&alloc, p, sizeof(alloc)))
			return -EFAULT;
		return ion_alloc(client, alloc.len, alloc.align, alloc.heap_id_mask, alloc.flags,
				 &((struct ion_allocation_data __user *)p)->handle);
	case ION_IOC_FREE:
		if (get_user(val, (int __user *)p))
			return -EFAULT;
		return ion_free(client, val);
	case ION_IOC_MAP:
	case ION_IOC_SHARE:
		return ion_export(client, p);
	case ION_IOC_IMPORT:
	case ION_IOC_SYNC:
		if (get_user(val, &fd_data->fd))
			return -EFAULT;
		buf = dma_buf_get(val);
		if (IS_ERR(buf))
			return PTR_ERR(buf);
		if (!ion_system_buffer(buf))
			ret = -EINVAL;
		else if (cmd == ION_IOC_IMPORT)
			return ion_publish(client, buf, &fd_data->handle);
		else
			ret = dma_buf_end_cpu_access(buf, DMA_BIDIRECTIONAL);
		dma_buf_put(buf);
		return ret;
	case ION_IOC_CUSTOM:
		if (copy_from_user(&custom, p, sizeof(custom)))
			return -EFAULT;
		if (custom.cmd)
			return -EOPNOTSUPP;
		if (copy_from_user(&sync, (void __user *)custom.arg, sizeof(sync)))
			return -EFAULT;
		return ion_sync(client, sync.sys_cmd, sync.handle, sync.va, sync.size, sync.type);
	default:
		return -ENOTTY;
	}
}

#ifdef CONFIG_COMPAT
struct ion_alloc32 {
	u32 len, align, mask, flags;
	s32 handle;
};

struct ion_custom32 {
	u32 cmd, arg;
};

struct ion_cache_req32 {
	u32 sys_cmd, pad;
	s32 handle;
	u32 va, size, type;
	u64 iova;
};

static long ion_compat_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *p = compat_ptr(arg);
	struct ion_alloc32 a;
	struct ion_custom32 custom;
	struct ion_cache_req32 sync;

	switch (cmd) {
	case _IOWR(ION_IOC_MAGIC, 0, struct ion_alloc32):
		if (copy_from_user(&a, p, sizeof(a)))
			return -EFAULT;
		return ion_alloc(file->private_data, a.len, a.align, a.mask, a.flags,
				 &((struct ion_alloc32 __user *)p)->handle);
	case _IOWR(ION_IOC_MAGIC, 6, struct ion_custom32):
		if (copy_from_user(&custom, p, sizeof(custom)))
			return -EFAULT;
		if (custom.cmd)
			return -EOPNOTSUPP;
		if (copy_from_user(&sync, compat_ptr(custom.arg), sizeof(sync)))
			return -EFAULT;
		return ion_sync(file->private_data, sync.sys_cmd, sync.handle, sync.va,
				sync.size, sync.type);
	case ION_IOC_ALLOC:
	case ION_IOC_CUSTOM:
		return -ENOTTY;
	default:
		return ion_ioctl(file, cmd, (unsigned long)p);
	}
}
#endif

static const struct file_operations ion_fops = {
	.owner = THIS_MODULE,
	.open = ion_open,
	.release = ion_close,
	.unlocked_ioctl = ion_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = ion_compat_ioctl,
#endif
};

static struct miscdevice ion_device = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "ion",
	.fops = &ion_fops,
};

static int __init ion_init(void)
{
	return misc_register(&ion_device);
}
late_initcall(ion_init);
MODULE_IMPORT_NS("DMA_BUF");
