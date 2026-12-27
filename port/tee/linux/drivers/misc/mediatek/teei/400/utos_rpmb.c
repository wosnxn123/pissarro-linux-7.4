// SPDX-License-Identifier: GPL-2.0-only
/* MT6877 uTOS 400: route authenticated requests to the boot UFS region.
 * The original ABI is drivers/char/rpmb/rpmb-mtk.c in the Rely tree.
 * Keys and authentication stay in the provisioned hardware and uTOS.
 */
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/of.h>
#include <linux/random.h>
#include <linux/rpmb.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <pissarro_utos.h>
#include <utos_protocol.h>

static_assert(sizeof(struct rpmb_frame) == UT_RPMB_FRAME);

static int utos_rpmb_match(struct device *dev, const void *unused)
{
	struct rpmb_dev *rdev = to_rpmb_dev(dev);
	struct device *parent = dev->parent;

	if (rdev->descr.type != RPMB_TYPE_UFS || !parent ||
	    strcmp(dev_name(parent), "ufs_rpmb0"))
		return 0;
	for (; parent; parent = parent->parent)
		if (of_device_is_compatible(parent->of_node, "mediatek,mt6877-ufshci"))
			return 1;
	return 0;
}

static int utos_counter(struct rpmb_dev *rdev, u32 __user *arg)
{
	struct rpmb_frame *frame;
	int ret;

	/* UFS uses the frames as SCSI buffers, not kernel stack storage. */
	frame = kcalloc(2, sizeof(*frame), GFP_KERNEL);
	if (!frame)
		return -ENOMEM;
	frame[0].req_resp = cpu_to_be16(RPMB_GET_WRITE_COUNTER);
	get_random_bytes(frame[0].nonce, sizeof(frame[0].nonce));
	ret = rpmb_route_frames(rdev, (u8 *)frame, sizeof(*frame),
				(u8 *)(frame + 1), sizeof(*frame));
	if (!ret) {
		if (frame[1].result || frame[1].req_resp != cpu_to_be16(RPMB_GET_WRITE_COUNTER << 8) ||
		    memcmp(frame[0].nonce, frame[1].nonce, sizeof(frame[0].nonce)))
			ret = -EIO;
		else
			ret = put_user(be32_to_cpu(frame[1].write_counter), arg);
	}
	kfree_sensitive(frame);
	return ret;
}

static int utos_transfer(struct rpmb_dev *rdev, unsigned int cmd, u32 __user *arg)
{
	struct rpmb_frame *frame;
	bool write = cmd == UT_RPMB_WRITE;
	u32 size, count;
	int ret;

	if (get_user(size, arg))
		return -EFAULT;
	if (!utos_valid_transfer(cmd, size, rdev->descr.reliable_wr_count))
		return -EINVAL;
	count = size / sizeof(*frame);
	frame = memdup_user(arg + 1, size);
	if (IS_ERR(frame))
		return PTR_ERR(frame);
	ret = -EINVAL;
	if (write) {
		for (u32 i = 0; i < count; i++)
			if (frame[i].req_resp != cpu_to_be16(RPMB_WRITE_DATA) ||
			    frame[i].block_count != cpu_to_be16(count))
				goto out;
	} else {
		if (frame->req_resp != cpu_to_be16(RPMB_READ_DATA))
			goto out;
		/* uTOS uses the eMMC convention of leaving this zero. */
		frame->block_count = cpu_to_be16(count);
	}
	/* UFS completes the OUT transfer before using the same buffer for IN.
	 * For writes only frame 0 is replaced by the authenticated response.
	 */
	ret = rpmb_route_frames(rdev, (u8 *)frame, write ? size : sizeof(*frame),
				(u8 *)frame, write ? sizeof(*frame) : size);
	if (!ret && copy_to_user(arg + 1, frame, size))
		ret = -EFAULT;
out:
	kfree_sensitive(frame);
	return ret;
}

static long utos_rpmb_ioctl(struct file *file, unsigned int cmd, unsigned long data)
{
	u32 __user *arg = (u32 __user *)data;
	struct rpmb_dev *rdev;
	int ret;

	if (cmd < UT_RPMB_WRITE || cmd > UT_RPMB_WRITE_LIMIT)
		return -ENOTTY;
	if (READ_ONCE(soter_error_flag))
		return -EIO;
	rdev = rpmb_dev_find_device(NULL, NULL, utos_rpmb_match);
	if (!rdev)
		return -ENODEV;
	switch (cmd) {
	case UT_RPMB_COUNTER:
		ret = utos_counter(rdev, arg);
		break;
	case UT_RPMB_WRITE_LIMIT:
		ret = put_user(rdev->descr.reliable_wr_count, arg);
		break;
	default:
		ret = utos_transfer(rdev, cmd, arg);
	}
	rpmb_dev_put(rdev);
	return ret;
}

static const struct file_operations utos_rpmb_ops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = utos_rpmb_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static struct miscdevice utos_rpmb = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "rpmb0",
	.fops = &utos_rpmb_ops,
};

int utos_rpmb_register(struct device *parent)
{
	utos_rpmb.parent = parent;
	return misc_register(&utos_rpmb);
}
