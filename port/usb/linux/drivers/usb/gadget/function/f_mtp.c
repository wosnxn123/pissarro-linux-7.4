// SPDX-License-Identifier: GPL-2.0-only
/*
 * Android MTP/PTP gadget transport, adapted from the Rely pissarro kernel's
 * drivers/usb/gadget/function/{f_mtp.c,f_mtp.h,f_ptp.c}.
 * Copyright (C) 2010, 2014 Google, Inc.
 * Mike Lockwood <lockwood@android.com>
 * Badhri Jagan Sridharan <badhri@android.com>
 */

#include <linux/compat.h>
#include <linux/completion.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/usb/composite.h>
#include <uapi/linux/usb/f_mtp.h>

#include "configfs.h"

#define MTP_BULK_SIZE		SZ_16K
#define MTP_EVENT_SIZE		28
#define MTP_REQ_CANCEL		0x64
#define MTP_REQ_GET_DEVICE_STATUS 0x67
#define MTP_RESPONSE_OK		0x2001
#define MTP_RESPONSE_DEVICE_BUSY 0x2019

enum mtp_endpoint {
	MTP_IN,
	MTP_OUT,
	MTP_INTR,
	MTP_NUM_EPS,
};

struct mtp_data_header {
	__le32 length;
	__le16 type;
	__le16 command;
	__le32 transaction_id;
};

/* One Android media server, with either MTP or PTP bound to a UDC. */
struct mtp_dev {
	struct miscdevice misc;
	struct kref ref;
	unsigned int instances;
	struct usb_gadget *gadget;
	struct usb_request *req[MTP_NUM_EPS];

	spinlock_t lock;
	wait_queue_head_t wait;
	unsigned int disconnects;
	bool online;
	bool dead;
	bool opened;
	bool busy;
	int abort;
	struct usb_request *bulk;
	bool event_busy;
	void *buf;
};

struct mtp_instance {
	struct usb_function_instance fi;
	struct mtp_dev *dev;
	struct usb_os_desc os_desc;
	struct usb_os_desc_table table;
	struct config_group *os_group;
	char compat_id[16];
};

/* Serializes instance lifetime and the claim on the shared transport. */
static DEFINE_MUTEX(mtp_lock);
static struct mtp_dev *mtp_shared;

static struct mtp_instance *mtp_opts(struct usb_function *f)
{
	return container_of(f->fi, struct mtp_instance, fi);
}

/* An interrupt event may be sent while a bulk read is waiting for a command. */
static int mtp_begin(struct mtp_dev *dev)
{
	guard(spinlock_irq)(&dev->lock);

	if (!dev->online)
		return -ENODEV;
	if (dev->busy)
		return -EBUSY;
	dev->busy = true;
	dev->abort = 0;
	return 0;
}

static int mtp_end(struct mtp_dev *dev, int ret)
{
	guard(spinlock_irq)(&dev->lock);

	dev->busy = false;
	return dev->abort ?: ret;
}

static void mtp_complete(struct usb_ep *ep, struct usb_request *req)
{
	complete(req->context);
}

/*
 * Hold the endpoint only for the USB portion of a transfer. Unbind can
 * drain this even when the server is stalled in user access or filesystem
 * I/O. A disconnect aborts the whole bulk operation, including later chunks
 * if a new host connects before the caller runs again.
 */
static int mtp_submit(struct mtp_dev *dev, enum mtp_endpoint which,
		      void *buf, unsigned int len, bool last)
{
	DECLARE_COMPLETION_ONSTACK(done);
	struct usb_request *req;
	bool event = which == MTP_INTR;
	long waited;
	int ret;

	spin_lock_irq(&dev->lock);
	if (!dev->online) {
		ret = -ENODEV;
		goto unlock;
	}
	if (!event && dev->abort) {
		ret = dev->abort;
		goto unlock;
	}
	if (event && dev->event_busy) {
		ret = -EBUSY;
		goto unlock;
	}

	req = dev->req[which];
	req->buf = buf;
	req->length = len;
	if (which == MTP_OUT)
		req->length = usb_ep_align_maybe(dev->gadget, req->ep, len);
	req->zero = which == MTP_IN && last && len && !(len % req->ep->maxpacket);
	req->context = &done;
	ret = usb_ep_queue(req->ep, req, GFP_ATOMIC);
	if (ret)
		goto unlock;
	if (event)
		dev->event_busy = true;
	else
		dev->bulk = req;
	spin_unlock_irq(&dev->lock);

	waited = wait_for_completion_interruptible_timeout(&done,
					event ? HZ : MAX_SCHEDULE_TIMEOUT);
	if (waited <= 0) {
		spin_lock_irq(&dev->lock);
		if (dev->online && !completion_done(&done))
			usb_ep_dequeue(req->ep, req);
		spin_unlock_irq(&dev->lock);
		/* Dequeue is asynchronous; neither buf nor done may go away. */
		wait_for_completion(&done);
	}

	spin_lock_irq(&dev->lock);
	if (waited <= 0 && req->status)
		ret = waited ? -EINTR : -ETIME;
	else if (req->status)
		ret = req->status;
	else if (req->actual > len)
		ret = -EOVERFLOW;
	else if (which != MTP_OUT && req->actual != len)
		ret = -EIO;
	else
		ret = req->actual;
	if (event) {
		dev->event_busy = false;
	} else {
		dev->bulk = NULL;
		if (dev->abort)
			ret = dev->abort;
	}
	if (!dev->online)
		wake_up_all(&dev->wait);
unlock:
	spin_unlock_irq(&dev->lock);
	return ret;
}

static ssize_t mtp_read(struct file *fp, char __user *buf, size_t count, loff_t *pos)
{
	struct mtp_dev *dev = fp->private_data;
	unsigned int seq = READ_ONCE(dev->disconnects);
	int ret;

	if (!count)
		return 0;
	if (count > MTP_BULK_SIZE)
		return -EINVAL;
	if (!(fp->f_flags & O_NONBLOCK)) {
		ret = wait_event_interruptible(dev->wait, READ_ONCE(dev->online) ||
			READ_ONCE(dev->dead) || READ_ONCE(dev->disconnects) != seq);
		if (ret)
			return ret;
	}
	ret = mtp_begin(dev);
	if (ret)
		return ret;
	/* A previous packet-aligned transaction may have left a ZLP. */
	do {
		ret = mtp_submit(dev, MTP_OUT, dev->buf, count, false);
	} while (!ret);
	if (ret > 0 && copy_to_user(buf, dev->buf, ret))
		ret = -EFAULT;
	return mtp_end(dev, ret);
}

/* Fill each non-final packet completely, even after a short file read. */
static int mtp_send(struct mtp_dev *dev, const char __user *src,
		    struct file *file, loff_t offset, u64 left,
		    const struct mtp_file_range *header)
{
	unsigned int filled = 0;
	int ret;

	if (header) {
		struct mtp_data_header *h = dev->buf;

		filled = sizeof(*h);
		left += filled;
		h->length = cpu_to_le32(min_t(u64, left, U32_MAX));
		h->type = cpu_to_le16(2);
		h->command = cpu_to_le16(header->command);
		h->transaction_id = cpu_to_le32(header->transaction_id);
	}
	do {
		unsigned int n = min_t(u64, left, MTP_BULK_SIZE);

		if (file) {
			while (filled < n) {
				ret = kernel_read(file, dev->buf + filled,
						  n - filled, &offset);
				if (ret <= 0)
					return ret ?: -EIO;
				filled += ret;
			}
		} else {
			if (copy_from_user(dev->buf, src, n))
				return -EFAULT;
			src += n;
		}
		left -= n;
		ret = mtp_submit(dev, MTP_IN, dev->buf, n, !left);
		if (ret < 0)
			return ret;
		filled = 0;
	} while (left);
	return 0;
}

static ssize_t mtp_write(struct file *fp, const char __user *buf,
			 size_t count, loff_t *pos)
{
	struct mtp_dev *dev = fp->private_data;
	int ret = mtp_begin(dev);

	if (ret)
		return ret;
	ret = mtp_send(dev, buf, NULL, 0, count, NULL);
	return mtp_end(dev, ret ?: (int)count);
}

static int mtp_receive(struct mtp_dev *dev, struct file *file, loff_t offset,
		       u64 left)
{
	/* 0xffffffff is the Android sentinel for an unknown object length. */
	bool unknown = left == U32_MAX;

	while (left) {
		unsigned int n = min_t(u64, left, MTP_BULK_SIZE);
		int written = 0, received, ret;

		received = mtp_submit(dev, MTP_OUT, dev->buf, n, false);
		if (received < 0)
			return received;
		while (written < received) {
			ret = kernel_write(file, dev->buf + written,
					   received - written, &offset);
			if (ret <= 0)
				return ret ?: -EIO;
			written += ret;
		}
		if (received < n)
			return unknown ? 0 : -EIO;
		if (!unknown)
			left -= received;
	}
	return 0;
}

static long mtp_file_io(struct mtp_dev *dev, unsigned int cmd,
			const struct mtp_file_range *range)
{
	bool receive = cmd == MTP_RECEIVE_FILE;
	struct file *file;
	int ret;

	if (range->offset < 0 || range->length < 0 ||
	    range->length > S64_MAX - range->offset)
		return -EINVAL;
	CLASS(fd, fd)(range->fd);
	if (fd_empty(fd))
		return -EBADF;
	file = fd_file(fd);
	if (!(file->f_mode & (receive ? FMODE_WRITE : FMODE_READ)))
		return -EBADF;
	if (!S_ISREG(file_inode(file)->i_mode) ||
	    !(file->f_mode & (receive ? FMODE_PWRITE : FMODE_PREAD)))
		return -EINVAL;

	/* Stay in the calling task for credentials, LSM and file size limits. */
	ret = mtp_begin(dev);
	if (ret)
		return ret;
	if (receive)
		ret = mtp_receive(dev, file, range->offset, range->length);
	else
		ret = mtp_send(dev, NULL, file, range->offset, range->length,
			       cmd == MTP_SEND_FILE_WITH_HEADER ? range : NULL);
	return mtp_end(dev, ret);
}

static long mtp_send_event(struct mtp_dev *dev, void __user *data, size_t len)
{
	void *buf;
	int ret;

	if (!len || len > MTP_EVENT_SIZE)
		return -EINVAL;
	buf = memdup_user(data, len);
	if (IS_ERR(buf))
		return PTR_ERR(buf);
	ret = mtp_submit(dev, MTP_INTR, buf, len, false);
	kfree(buf);
	return ret < 0 ? ret : 0;
}

static long mtp_ioctl(struct file *fp, unsigned int cmd, unsigned long arg)
{
	void __user *p = (void __user *)arg;
	struct mtp_file_range range;
	struct mtp_event event;

	switch (cmd) {
	case MTP_SEND_FILE:
	case MTP_RECEIVE_FILE:
	case MTP_SEND_FILE_WITH_HEADER:
		if (copy_from_user(&range, p, sizeof(range)))
			return -EFAULT;
		return mtp_file_io(fp->private_data, cmd, &range);
	case MTP_SEND_EVENT:
		if (copy_from_user(&event, p, sizeof(event)))
			return -EFAULT;
		return mtp_send_event(fp->private_data, event.data, event.length);
	default:
		return -ENOTTY;
	}
}

#ifdef CONFIG_COMPAT
struct compat_mtp_event {
	compat_size_t length;
	compat_uptr_t data;
};

struct compat_mtp_file_range {
	compat_int_t fd;
	compat_s64 offset;
	compat_s64 length;
	u16 command;
	u32 transaction_id;
};

static long mtp_compat_ioctl(struct file *fp, unsigned int cmd, unsigned long arg)
{
	struct compat_mtp_file_range r;
	struct compat_mtp_event event;
	struct mtp_file_range range;
	void __user *p = compat_ptr(arg);

	switch (cmd) {
	case _IOW('M', 3, struct compat_mtp_event):
		if (copy_from_user(&event, p, sizeof(event)))
			return -EFAULT;
		return mtp_send_event(fp->private_data, compat_ptr(event.data),
				      event.length);
	case _IOW('M', 0, struct compat_mtp_file_range):
		cmd = MTP_SEND_FILE;
		break;
	case _IOW('M', 1, struct compat_mtp_file_range):
		cmd = MTP_RECEIVE_FILE;
		break;
	case _IOW('M', 4, struct compat_mtp_file_range):
		cmd = MTP_SEND_FILE_WITH_HEADER;
		break;
	default:
		return -ENOTTY;
	}
	if (copy_from_user(&r, p, sizeof(r)))
		return -EFAULT;
	range.fd = r.fd;
	range.offset = r.offset;
	range.length = r.length;
	range.command = r.command;
	range.transaction_id = r.transaction_id;
	return mtp_file_io(fp->private_data, cmd, &range);
}
#endif

static void mtp_destroy(struct kref *ref)
{
	struct mtp_dev *dev = container_of(ref, struct mtp_dev, ref);

	kfree(dev->buf);
	kfree(dev);
}

static int mtp_open(struct inode *inode, struct file *fp)
{
	struct mtp_dev *dev = container_of(fp->private_data, struct mtp_dev, misc);

	/* misc_open serializes this with misc_deregister. */
	guard(spinlock_irq)(&dev->lock);
	if (dev->opened)
		return -EBUSY;
	dev->opened = true;
	kref_get(&dev->ref);
	fp->private_data = dev;
	return stream_open(inode, fp);
}

static int mtp_release(struct inode *inode, struct file *fp)
{
	struct mtp_dev *dev = fp->private_data;

	spin_lock_irq(&dev->lock);
	dev->opened = false;
	spin_unlock_irq(&dev->lock);
	kref_put(&dev->ref, mtp_destroy);
	return 0;
}

static const struct file_operations mtp_fops = {
	.owner = THIS_MODULE,
	.open = mtp_open,
	.release = mtp_release,
	.read = mtp_read,
	.write = mtp_write,
	.unlocked_ioctl = mtp_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = mtp_compat_ioctl,
#endif
};

static int mtp_setup(struct usb_function *f, const struct usb_ctrlrequest *ctrl)
{
	struct mtp_instance *opts = mtp_opts(f);
	struct mtp_dev *dev = opts->dev;
	struct usb_composite_dev *cdev = f->config->cdev;
	struct usb_request *req = cdev->req;
	u16 len = le16_to_cpu(ctrl->wLength);
	__le16 *status = req->buf;
	unsigned long flags;

	if (ctrl->wValue || le16_to_cpu(ctrl->wIndex) != opts->table.if_id)
		return -EOPNOTSUPP;

	switch (ctrl->bRequest) {
	case MTP_REQ_CANCEL:
		/* CancelTransaction carries a 16-bit code and a 32-bit ID. */
		if (ctrl->bRequestType != (USB_TYPE_CLASS | USB_RECIP_INTERFACE) ||
		    len != 6)
			return -EOPNOTSUPP;
		spin_lock_irqsave(&dev->lock, flags);
		if (dev->online && dev->busy && !dev->abort) {
			dev->abort = -ECANCELED;
			if (dev->bulk)
				usb_ep_dequeue(dev->bulk->ep, dev->bulk);
		}
		spin_unlock_irqrestore(&dev->lock, flags);
		req->length = len;
		break;
	case MTP_REQ_GET_DEVICE_STATUS:
		if (ctrl->bRequestType != (USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE))
			return -EOPNOTSUPP;
		status[0] = cpu_to_le16(4);
		spin_lock_irqsave(&dev->lock, flags);
		status[1] = cpu_to_le16(dev->busy && dev->abort == -ECANCELED ?
					MTP_RESPONSE_DEVICE_BUSY : MTP_RESPONSE_OK);
		spin_unlock_irqrestore(&dev->lock, flags);
		req->length = min_t(u16, len, 4);
		break;
	default:
		return -EOPNOTSUPP;
	}
	req->zero = req->length < len;
	return usb_ep_queue(cdev->gadget->ep0, req, GFP_ATOMIC);
}

static void mtp_disable(struct usb_function *f)
{
	struct mtp_dev *dev = mtp_opts(f)->dev;
	unsigned long flags;
	bool online;
	int i;

	spin_lock_irqsave(&dev->lock, flags);
	online = dev->online;
	dev->online = false;
	dev->disconnects++;
	if (dev->busy)
		dev->abort = -ENODEV;
	spin_unlock_irqrestore(&dev->lock, flags);
	if (online)
		for (i = 0; i < MTP_NUM_EPS; i++)
			usb_ep_disable(dev->req[i]->ep);
	wake_up_all(&dev->wait);
}

static int mtp_set_alt(struct usb_function *f, unsigned int intf, unsigned int alt)
{
	struct mtp_dev *dev = mtp_opts(f)->dev;
	unsigned long flags;
	int i, ret;

	if (alt || intf != mtp_opts(f)->table.if_id)
		return -EINVAL;
	if (READ_ONCE(dev->online))
		mtp_disable(f);
	for (i = 0; i < MTP_NUM_EPS; i++) {
		struct usb_ep *ep = dev->req[i]->ep;

		ret = config_ep_by_speed(dev->gadget, f, ep);
		if (ret)
			goto fail;
		ret = usb_ep_enable(ep);
		if (ret)
			goto fail;
	}
	spin_lock_irqsave(&dev->lock, flags);
	dev->online = true;
	spin_unlock_irqrestore(&dev->lock, flags);
	wake_up_all(&dev->wait);
	return 0;
fail:
	while (i--)
		usb_ep_disable(dev->req[i]->ep);
	return ret;
}

static void mtp_free_requests(struct mtp_dev *dev)
{
	int i;

	for (i = 0; i < MTP_NUM_EPS; i++) {
		struct usb_request *req = dev->req[i];

		if (req) {
			usb_ep_free_request(req->ep, req);
			dev->req[i] = NULL;
		}
	}
}

static int mtp_bind(struct usb_configuration *c, struct usb_function *f)
{
	struct mtp_instance *opts = mtp_opts(f);
	struct mtp_dev *dev = opts->dev;
	struct usb_composite_dev *cdev = c->cdev;
	struct usb_interface_descriptor intf = {
		.bLength = USB_DT_INTERFACE_SIZE,
		.bDescriptorType = USB_DT_INTERFACE,
		.bNumEndpoints = MTP_NUM_EPS,
		.bInterfaceClass = USB_CLASS_STILL_IMAGE,
		.bInterfaceSubClass = 1,
		.bInterfaceProtocol = 1,
	};
	struct usb_endpoint_descriptor ep[MTP_NUM_EPS] = {
		[MTP_IN] = {
			.bLength = USB_DT_ENDPOINT_SIZE,
			.bDescriptorType = USB_DT_ENDPOINT,
			.bEndpointAddress = USB_DIR_IN,
			.bmAttributes = USB_ENDPOINT_XFER_BULK,
		},
		[MTP_OUT] = {
			.bLength = USB_DT_ENDPOINT_SIZE,
			.bDescriptorType = USB_DT_ENDPOINT,
			.bEndpointAddress = USB_DIR_OUT,
			.bmAttributes = USB_ENDPOINT_XFER_BULK,
		},
		[MTP_INTR] = {
			.bLength = USB_DT_ENDPOINT_SIZE,
			.bDescriptorType = USB_DT_ENDPOINT,
			.bEndpointAddress = USB_DIR_IN,
			.bmAttributes = USB_ENDPOINT_XFER_INT,
			.wMaxPacketSize = cpu_to_le16(MTP_EVENT_SIZE),
			.bInterval = 6,
		},
	};
	struct usb_endpoint_descriptor hs_in, hs_out, ss_in, ss_out;
	struct usb_ss_ep_comp_descriptor bulk_comp = {
		.bLength = USB_DT_SS_EP_COMP_SIZE,
		.bDescriptorType = USB_DT_SS_ENDPOINT_COMP,
		.bMaxBurst = 15,
	};
	struct usb_ss_ep_comp_descriptor intr_comp = {
		.bLength = USB_DT_SS_EP_COMP_SIZE,
		.bDescriptorType = USB_DT_SS_ENDPOINT_COMP,
		.wBytesPerInterval = cpu_to_le16(MTP_EVENT_SIZE),
	};
	struct usb_descriptor_header *fs[] = {
		(void *)&intf, (void *)&ep[MTP_IN], (void *)&ep[MTP_OUT],
		(void *)&ep[MTP_INTR], NULL,
	};
	struct usb_descriptor_header *hs[] = {
		(void *)&intf, (void *)&hs_in, (void *)&hs_out,
		(void *)&ep[MTP_INTR], NULL,
	};
	struct usb_descriptor_header *ss[] = {
		(void *)&intf, (void *)&ss_in, (void *)&bulk_comp,
		(void *)&ss_out, (void *)&bulk_comp, (void *)&ep[MTP_INTR],
		(void *)&intr_comp, NULL,
	};
	struct usb_string strings[] = { { .s = "MTP" }, {} };
	struct usb_gadget_strings en = { .language = 0x409, .strings = strings };
	struct usb_gadget_strings *tables[] = { &en, NULL };
	struct usb_string *s;
	int ret, i;

	guard(mutex)(&mtp_lock);
	if (dev->gadget)
		return -EBUSY;
	ret = usb_interface_id(c, f);
	if (ret < 0)
		return ret;
	intf.bInterfaceNumber = ret;
	/* libmtp detects MTP by this string. PTP has no MTP interface label. */
	if (!strcmp(f->name, "mtp")) {
		s = usb_gstrings_attach(cdev, tables, 1);
		if (IS_ERR(s))
			return PTR_ERR(s);
		intf.iInterface = s[0].id;
	}
	for (i = 0; i < MTP_NUM_EPS; i++) {
		struct usb_ep *usb_ep = usb_ep_autoconfig(cdev->gadget, &ep[i]);

		if (!usb_ep) {
			ret = -ENODEV;
			goto fail;
		}
		dev->req[i] = usb_ep_alloc_request(usb_ep, GFP_KERNEL);
		if (!dev->req[i]) {
			ret = -ENOMEM;
			goto fail;
		}
		dev->req[i]->complete = mtp_complete;
	}
	hs_in = ss_in = ep[MTP_IN];
	hs_out = ss_out = ep[MTP_OUT];
	hs_in.wMaxPacketSize = hs_out.wMaxPacketSize = cpu_to_le16(512);
	ss_in.wMaxPacketSize = ss_out.wMaxPacketSize = cpu_to_le16(1024);
	ret = usb_assign_descriptors(f, fs, hs, ss, ss);
	if (ret)
		goto fail;
	opts->table.if_id = intf.bInterfaceNumber;
	if (cdev->use_os_string) {
		opts->table.os_desc = &opts->os_desc;
		f->os_desc_table = &opts->table;
		f->os_desc_n = 1;
	}
	dev->gadget = cdev->gadget;
	return 0;
fail:
	mtp_free_requests(dev);
	return ret;
}

static bool mtp_idle(struct mtp_dev *dev)
{
	guard(spinlock_irq)(&dev->lock);

	return !dev->bulk && !dev->event_busy;
}

static void mtp_unbind(struct usb_configuration *c, struct usb_function *f)
{
	struct mtp_dev *dev = mtp_opts(f)->dev;

	mtp_disable(f);
	wait_event(dev->wait, mtp_idle(dev));
	mtp_free_requests(dev);
	usb_free_all_descriptors(f);
	f->os_desc_table = NULL;
	f->os_desc_n = 0;
	guard(mutex)(&mtp_lock);
	dev->gadget = NULL;
}

static void mtp_free(struct usb_function *f)
{
	kfree(f);
}

static struct usb_function *mtp_alloc(struct usb_function_instance *fi)
{
	struct usb_function *f = kzalloc_obj(*f);

	if (!f)
		return ERR_PTR(-ENOMEM);
	f->name = fi->fd->name;
	f->bind = mtp_bind;
	f->unbind = mtp_unbind;
	f->set_alt = mtp_set_alt;
	f->disable = mtp_disable;
	f->setup = mtp_setup;
	f->free_func = mtp_free;
	return f;
}

static void mtp_item_release(struct config_item *item)
{
	usb_put_function_instance(container_of(to_config_group(item),
					       struct usb_function_instance, group));
}

static const struct configfs_item_operations mtp_item_ops = {
	.release = mtp_item_release,
};

static const struct config_item_type mtp_func_type = {
	.ct_item_ops = &mtp_item_ops,
	.ct_owner = THIS_MODULE,
};

static void mtp_free_inst(struct usb_function_instance *fi)
{
	struct mtp_instance *opts = container_of(fi, struct mtp_instance, fi);
	struct mtp_dev *dev = opts->dev;

	guard(mutex)(&mtp_lock);
	if (!--dev->instances) {
		misc_deregister(&dev->misc);
		mtp_shared = NULL;
		/* Old open files must never see a replacement gadget. */
		WRITE_ONCE(dev->dead, true);
		wake_up_all(&dev->wait);
		kref_put(&dev->ref, mtp_destroy);
	}
	kfree(opts->os_group);
	kfree(opts);
}

static struct mtp_dev *mtp_create(void)
{
	struct mtp_dev *dev;
	int ret;

	dev = kzalloc_obj(*dev);
	if (!dev)
		return ERR_PTR(-ENOMEM);
	dev->buf = kmalloc(MTP_BULK_SIZE, GFP_KERNEL);
	if (!dev->buf) {
		kfree(dev);
		return ERR_PTR(-ENOMEM);
	}
	kref_init(&dev->ref);
	spin_lock_init(&dev->lock);
	init_waitqueue_head(&dev->wait);
	dev->misc.minor = MISC_DYNAMIC_MINOR;
	dev->misc.name = "mtp_usb";
	dev->misc.fops = &mtp_fops;
	ret = misc_register(&dev->misc);
	if (ret) {
		kref_put(&dev->ref, mtp_destroy);
		return ERR_PTR(ret);
	}
	return dev;
}

static struct usb_function_instance *mtp_alloc_inst(void)
{
	struct mtp_instance *opts;
	struct usb_os_desc *desc;
	struct config_group *group;
	char *name = "MTP";

	opts = kzalloc_obj(*opts);
	if (!opts)
		return ERR_PTR(-ENOMEM);
	opts->fi.free_func_inst = mtp_free_inst;
	config_group_init_type_name(&opts->fi.group, "", &mtp_func_type);
	desc = &opts->os_desc;
	desc->ext_compat_id = opts->compat_id;
	INIT_LIST_HEAD(&desc->ext_prop);
	group = usb_os_desc_prepare_interf_dir(&opts->fi.group, 1, &desc, &name,
					       THIS_MODULE);
	if (IS_ERR(group)) {
		kfree(opts);
		return ERR_CAST(group);
	}
	opts->os_group = group;
	guard(mutex)(&mtp_lock);
	if (!mtp_shared) {
		struct mtp_dev *dev = mtp_create();

		if (IS_ERR(dev)) {
			kfree(group);
			kfree(opts);
			return ERR_CAST(dev);
		}
		mtp_shared = dev;
	}
	opts->dev = mtp_shared;
	mtp_shared->instances++;
	return &opts->fi;
}

DECLARE_USB_FUNCTION(mtp, mtp_alloc_inst, mtp_alloc);
DECLARE_USB_FUNCTION(ptp, mtp_alloc_inst, mtp_alloc);

static int __init mtp_init(void)
{
	int ret;

	ret = usb_function_register(&mtpusb_func);
	if (ret)
		return ret;
	ret = usb_function_register(&ptpusb_func);
	if (ret)
		usb_function_unregister(&mtpusb_func);
	return ret;
}
module_init(mtp_init);

static void __exit mtp_exit(void)
{
	usb_function_unregister(&ptpusb_func);
	usb_function_unregister(&mtpusb_func);
}
module_exit(mtp_exit);

MODULE_DESCRIPTION("Android MTP and PTP gadget functions");
MODULE_LICENSE("GPL");
