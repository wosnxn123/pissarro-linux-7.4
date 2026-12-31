// SPDX-License-Identifier: GPL-2.0-only
/*
 * Android Open Accessory, adapted from Rely's f_accessory.c.
 * Copyright (C) 2011 Google, Inc.
 * Mike Lockwood <lockwood@android.com>
 */
#include <linux/compat.h>
#include <linux/completion.h>
#include <linux/fs.h>
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/usb/composite.h>
#include <linux/workqueue.h>
#include <uapi/linux/usb/f_accessory.h>

#include "configfs.h"

#define ACC_STRING_SIZE	256
#define ACC_TX_COUNT	4
#define ACC_BULK_SIZE	SZ_16K

/* The request lives only while bound. The buffer can outlive unbind if a
 * userspace copy is stalled. Only allocate it on first use of this slot.
 */
struct acc_io {
	struct usb_request *req;
	void *buf;
	struct completion done;
	int status;
	unsigned int actual;
};

struct acc_dev {
	struct usb_function_instance fi;
	struct miscdevice misc;
	struct kref ref;
	spinlock_t lock;
	bool dead;
	bool opened;
	bool disconnected;
	bool online;
	u8 interface;

	/* Negotiation belongs to the instance, not to a UDC binding. */
	struct usb_ctrlrequest setup;
	char strings[ACCESSORY_STRING_SERIAL + 1][ACC_STRING_SIZE];
	bool start_requested;
	u8 audio_mode;
	struct delayed_work events;
	bool protocol_event;
	unsigned int string_events;
	bool start_event;
	unsigned long start_time;

	wait_queue_head_t wait;
	struct mutex read_lock;
	struct mutex write_lock;
	struct acc_io rx;
	unsigned int offset;
	struct acc_io tx[ACC_TX_COUNT];
	unsigned int next_tx;
};

/* Android has a single /dev/usb_accessory, even with multiple UDCs. */
static atomic_t acc_claimed = ATOMIC_INIT(0);

static struct acc_dev *to_acc(struct usb_function_instance *fi)
{
	return container_of(fi, struct acc_dev, fi);
}

static void acc_destroy(struct kref *ref)
{
	struct acc_dev *dev = container_of(ref, struct acc_dev, ref);
	int i;

	kfree(dev->rx.buf);
	for (i = 0; i < ACC_TX_COUNT; i++)
		kfree(dev->tx[i].buf);
	kfree(dev);
}

/* UsbDeviceManager counts SENDSTRING events. Don't collapse all six into
 * one work item notification or let START overtake the strings.
 */
static char *acc_next_event(struct acc_dev *dev)
{
	unsigned long now = jiffies;

	guard(spinlock_irq)(&dev->lock);
	if (dev->dead)
		return NULL;
	if (dev->protocol_event) {
		dev->protocol_event = false;
		return "ACCESSORY=GETPROTOCOL";
	}
	if (dev->string_events) {
		dev->string_events--;
		return "ACCESSORY=SENDSTRING";
	}
	if (dev->start_event) {
		/* Let the status stage finish before Android switches UDCs. */
		if (time_before(now, dev->start_time)) {
			schedule_delayed_work(&dev->events, dev->start_time - now);
			return NULL;
		}
		dev->start_event = false;
		return "ACCESSORY=START";
	}
	return NULL;
}

static void acc_events(struct work_struct *work)
{
	struct acc_dev *dev = container_of(to_delayed_work(work), struct acc_dev, events);
	char *env[2] = {};

	while ((env[0] = acc_next_event(dev)))
		kobject_uevent_env(&dev->misc.this_device->kobj, KOBJ_CHANGE, env);
}

static void acc_control_complete(struct usb_ep *ep, struct usb_request *req)
{
	struct usb_composite_dev *cdev = ep->driver_data;
	struct acc_dev *dev = req->context;
	const struct usb_ctrlrequest *ctrl = &dev->setup;
	unsigned int index = le16_to_cpu(ctrl->wIndex);
	unsigned int len;
	unsigned long flags;

	cdev->setup_pending = false;
	spin_lock_irqsave(&dev->lock, flags);
	if (dev->dead || req->status || req->actual != req->length)
		goto out;

	switch (ctrl->bRequest) {
	case ACCESSORY_GET_PROTOCOL:
		memset(dev->strings, 0, sizeof(dev->strings));
		dev->start_requested = false;
		dev->audio_mode = 0;
		dev->protocol_event = true;
		dev->string_events = 0;
		dev->start_event = false;
		break;
	case ACCESSORY_SEND_STRING:
		len = min_t(unsigned int, req->actual, ACC_STRING_SIZE - 1);
		memcpy(dev->strings[index], req->buf, len);
		dev->strings[index][len] = '\0';
		dev->string_events++;
		break;
	case ACCESSORY_SET_AUDIO_MODE:
		dev->audio_mode = le16_to_cpu(ctrl->wValue);
		goto out;
	case ACCESSORY_START:
		dev->start_requested = true;
		dev->start_event = true;
		dev->start_time = jiffies + msecs_to_jiffies(10);
		break;
	}
	schedule_delayed_work(&dev->events, 0);
out:
	spin_unlock_irqrestore(&dev->lock, flags);
	kref_put(&dev->ref, acc_destroy);
}

/* Called under the owning configfs gadget's setup lock, including when
 * accessory.gs2 is not linked. EP0 serializes the data and status stages.
 */
int acc_ctrlrequest(struct usb_function_instance *fi,
		    struct usb_composite_dev *cdev,
		    const struct usb_ctrlrequest *ctrl)
{
	struct acc_dev *dev = to_acc(fi);
	struct usb_request *req = cdev->req;
	struct usb_ep *ep = cdev->gadget->ep0;
	u16 value = le16_to_cpu(ctrl->wValue);
	u16 index = le16_to_cpu(ctrl->wIndex);
	u16 len = le16_to_cpu(ctrl->wLength);
	int ret;

	if (ctrl->bRequestType == (USB_DIR_IN | USB_TYPE_VENDOR)) {
		if (ctrl->bRequest != ACCESSORY_GET_PROTOCOL)
			return -EOPNOTSUPP;
		if (value || index || len != sizeof(__le16))
			return -EINVAL;
		*(__le16 *)req->buf = cpu_to_le16(2);
	} else if (ctrl->bRequestType == (USB_DIR_OUT | USB_TYPE_VENDOR)) {
		switch (ctrl->bRequest) {
		case ACCESSORY_SEND_STRING:
			if (value || index >= ARRAY_SIZE(dev->strings) ||
			    !len || len > ACC_STRING_SIZE)
				return -EINVAL;
			break;
		case ACCESSORY_SET_AUDIO_MODE:
			if (value > 1 || index || len)
				return -EINVAL;
			break;
		case ACCESSORY_START:
			if (value || index || len)
				return -EINVAL;
			break;
		default:
			return -EOPNOTSUPP;
		}
	} else {
		return -EOPNOTSUPP;
	}

	/* The unlinked instance can disappear while an OUT transfer is pending. */
	kref_get(&dev->ref);
	dev->setup = *ctrl;
	ep->driver_data = cdev;
	req->context = dev;
	req->complete = acc_control_complete;
	req->length = len;
	req->zero = 0;
	cdev->setup_pending = true;
	ret = usb_ep_queue(ep, req, GFP_ATOMIC);
	if (ret) {
		cdev->setup_pending = false;
		kref_put(&dev->ref, acc_destroy);
	}
	return ret;
}

static long acc_ioctl(struct file *fp, unsigned int cmd, unsigned long arg)
{
	struct acc_dev *dev = fp->private_data;
	char str[ACC_STRING_SIZE];
	const char *src;
	size_t len;

	scoped_guard(spinlock_irq, &dev->lock) {
		if (dev->dead)
			return -ENODEV;
		if (cmd == ACCESSORY_IS_START_REQUESTED)
			return dev->start_requested;
		if (cmd == ACCESSORY_GET_AUDIO_MODE)
			return dev->audio_mode;
		/* Exactly six consecutive fixed-size ioctls on both ABIs. */
		if (cmd < ACCESSORY_GET_STRING_MANUFACTURER ||
		    cmd > ACCESSORY_GET_STRING_SERIAL)
			return -ENOTTY;
		src = dev->strings[cmd - ACCESSORY_GET_STRING_MANUFACTURER];
		len = strlen(src) + 1;
		memcpy(str, src, len);
	}
	if (copy_to_user((void __user *)arg, str, len))
		return -EFAULT;
	return len;
}

/* dummy_hcd may complete an IN request inline in usb_ep_queue(). Never
 * acquire the submission lock in this callback, including on cancellation.
 */
static void acc_complete(struct usb_ep *ep, struct usb_request *req)
{
	struct acc_io *io = req->context;

	io->status = req->status;
	io->actual = req->actual;
	complete(&io->done);
}

static int acc_submit(struct acc_dev *dev, struct acc_io *io,
		      unsigned int len, bool last)
{
	struct usb_request *req;

	guard(spinlock_irq)(&dev->lock);
	if (!dev->online || dev->disconnected)
		return -ENODEV;
	req = io->req;
	req->buf = io->buf;
	req->length = io == &dev->rx ? round_up(len, req->ep->maxpacket) : len;
	req->zero = last && !(len % req->ep->maxpacket);
	return usb_ep_queue(req->ep, req, GFP_ATOMIC);
}

static int acc_receive(struct acc_dev *dev, unsigned int count)
{
	struct acc_io *rx = &dev->rx;
	int ret;

	if (!rx->buf) {
		rx->buf = kmalloc(ACC_BULK_SIZE, GFP_KERNEL);
		if (!rx->buf)
			return -ENOMEM;
	}
	do {
		ret = acc_submit(dev, rx, count, false);
		if (ret)
			return ret;
		ret = wait_for_completion_interruptible(&rx->done);
		if (ret) {
			spin_lock_irq(&dev->lock);
			if (dev->online && !dev->disconnected && !completion_done(&rx->done))
				usb_ep_dequeue(rx->req->ep, rx->req);
			spin_unlock_irq(&dev->lock);
			/* A successful receive may have raced the signal. */
			wait_for_completion(&rx->done);
		}
		if (READ_ONCE(dev->disconnected) || rx->status == -ESHUTDOWN)
			return -ENODEV;
		if (rx->status)
			return ret ?: rx->status;
		/* Discard a trailing ZLP, not the next non-empty packet. */
	} while (!rx->actual);
	return 0;
}

static ssize_t acc_read(struct file *fp, char __user *buf, size_t count, loff_t *pos)
{
	struct acc_dev *dev = fp->private_data;
	struct acc_io *rx = &dev->rx;
	int ret;

	if (!count)
		return 0;
	if (mutex_lock_interruptible(&dev->read_lock))
		return -ERESTARTSYS;
	if (!(fp->f_flags & O_NONBLOCK)) {
		ret = wait_event_interruptible(dev->wait, READ_ONCE(dev->online) ||
					       READ_ONCE(dev->disconnected));
		if (ret)
			goto out;
	}
	if (READ_ONCE(dev->disconnected) || !READ_ONCE(dev->online)) {
		ret = -ENODEV;
		goto out;
	}
	if (dev->offset == rx->actual) {
		dev->offset = 0;
		rx->actual = 0;
		ret = acc_receive(dev, min_t(size_t, count, ACC_BULK_SIZE));
		if (ret) {
			rx->actual = 0;
			goto out;
		}
	}
	/* Keep the tail of an OUT packet rounded up to maxpacket. */
	count = min_t(size_t, count, rx->actual - dev->offset);
	if (copy_to_user(buf, rx->buf + dev->offset, count)) {
		ret = -EFAULT;
		goto out;
	}
	dev->offset += count;
	ret = count;
out:
	mutex_unlock(&dev->read_lock);
	return ret;
}

static ssize_t acc_write(struct file *fp, const char __user *buf,
			 size_t count, loff_t *pos)
{
	struct acc_dev *dev = fp->private_data;
	size_t written = 0;
	int ret = 0;

	if (mutex_lock_interruptible(&dev->write_lock))
		return -ERESTARTSYS;
	while (written < count) {
		struct acc_io *tx = &dev->tx[dev->next_tx];
		unsigned int len = min_t(size_t, count - written, ACC_BULK_SIZE);

		if (!READ_ONCE(dev->online) || READ_ONCE(dev->disconnected)) {
			ret = -ENODEV;
			break;
		}
		ret = wait_for_completion_interruptible(&tx->done);
		if (ret)
			break;
		if (!tx->buf)
			tx->buf = kmalloc(ACC_BULK_SIZE, GFP_KERNEL);
		if (!tx->buf)
			ret = -ENOMEM;
		else if (copy_from_user(tx->buf, buf + written, len))
			ret = -EFAULT;
		else
			ret = acc_submit(dev, tx, len, written + len == count);
		if (ret) {
			complete(&tx->done);
			break;
		}
		dev->next_tx = (dev->next_tx + 1) % ACC_TX_COUNT;
		written += len;
	}
	mutex_unlock(&dev->write_lock);
	return written ? written : ret;
}

static int acc_open(struct inode *inode, struct file *fp)
{
	struct acc_dev *dev = container_of(fp->private_data, struct acc_dev, misc);

	guard(spinlock_irq)(&dev->lock);
	if (dev->dead)
		return -ENODEV;
	if (dev->opened)
		return -EBUSY;
	dev->opened = true;
	dev->disconnected = false;
	kref_get(&dev->ref);
	fp->private_data = dev;
	return stream_open(inode, fp);
}

static int acc_release(struct inode *inode, struct file *fp)
{
	struct acc_dev *dev = fp->private_data;

	spin_lock_irq(&dev->lock);
	dev->offset = 0;
	dev->rx.actual = 0;
	dev->opened = false;
	spin_unlock_irq(&dev->lock);
	kref_put(&dev->ref, acc_destroy);
	return 0;
}

static const struct file_operations acc_fops = {
	.owner = THIS_MODULE,
	.open = acc_open,
	.release = acc_release,
	.read = acc_read,
	.write = acc_write,
	.unlocked_ioctl = acc_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = compat_ptr_ioctl,
#endif
};

static void acc_disable(struct usb_function *f)
{
	struct acc_dev *dev = to_acc(f->fi);
	unsigned long flags;
	bool online;

	spin_lock_irqsave(&dev->lock, flags);
	online = dev->online;
	dev->online = false;
	/* Only open clears this: never let a stale fd talk to a new host. */
	dev->disconnected = true;
	spin_unlock_irqrestore(&dev->lock, flags);
	if (online) {
		usb_ep_disable(dev->tx[0].req->ep);
		usb_ep_disable(dev->rx.req->ep);
	}
	wake_up_all(&dev->wait);
}

static int acc_set_alt(struct usb_function *f, unsigned int intf, unsigned int alt)
{
	struct acc_dev *dev = to_acc(f->fi);
	struct usb_gadget *gadget = f->config->cdev->gadget;
	struct usb_ep *in = dev->tx[0].req->ep;
	struct usb_ep *out = dev->rx.req->ep;
	unsigned long flags;
	int ret;

	if (alt || intf != dev->interface)
		return -EINVAL;
	if (READ_ONCE(dev->online))
		acc_disable(f);
	ret = config_ep_by_speed(gadget, f, in);
	if (ret)
		return ret;
	ret = config_ep_by_speed(gadget, f, out);
	if (ret)
		return ret;
	ret = usb_ep_enable(in);
	if (ret)
		return ret;
	ret = usb_ep_enable(out);
	if (ret) {
		usb_ep_disable(in);
		return ret;
	}
	spin_lock_irqsave(&dev->lock, flags);
	dev->online = true;
	spin_unlock_irqrestore(&dev->lock, flags);
	wake_up_all(&dev->wait);
	return 0;
}

static int acc_alloc_req(struct acc_io *io, struct usb_ep *ep)
{
	io->req = usb_ep_alloc_request(ep, GFP_KERNEL);
	if (!io->req)
		return -ENOMEM;
	io->req->context = io;
	io->req->complete = acc_complete;
	return 0;
}

static void acc_free_req(struct acc_io *io)
{
	if (io->req) {
		usb_ep_free_request(io->req->ep, io->req);
		io->req = NULL;
	}
}

static void acc_free_requests(struct acc_dev *dev)
{
	int i;

	for (i = 0; i < ACC_TX_COUNT; i++)
		acc_free_req(&dev->tx[i]);
	acc_free_req(&dev->rx);
}

static int acc_bind(struct usb_configuration *c, struct usb_function *f)
{
	struct acc_dev *dev = to_acc(f->fi);
	struct usb_interface_descriptor intf = {
		.bLength = USB_DT_INTERFACE_SIZE,
		.bDescriptorType = USB_DT_INTERFACE,
		.bNumEndpoints = 2,
		.bInterfaceClass = USB_CLASS_VENDOR_SPEC,
		.bInterfaceSubClass = USB_SUBCLASS_VENDOR_SPEC,
	};
	struct usb_endpoint_descriptor in = {
		.bLength = USB_DT_ENDPOINT_SIZE,
		.bDescriptorType = USB_DT_ENDPOINT,
		.bEndpointAddress = USB_DIR_IN,
		.bmAttributes = USB_ENDPOINT_XFER_BULK,
	};
	struct usb_endpoint_descriptor out = in, hs_in, hs_out, ss_in, ss_out;
	struct usb_ss_ep_comp_descriptor comp = {
		.bLength = USB_DT_SS_EP_COMP_SIZE,
		.bDescriptorType = USB_DT_SS_ENDPOINT_COMP,
	};
	struct usb_descriptor_header *fs[] = {
		(void *)&intf, (void *)&in, (void *)&out, NULL,
	};
	struct usb_descriptor_header *hs[] = {
		(void *)&intf, (void *)&hs_in, (void *)&hs_out, NULL,
	};
	struct usb_descriptor_header *ss[] = {
		(void *)&intf, (void *)&ss_in, (void *)&comp,
		(void *)&ss_out, (void *)&comp, NULL,
	};
	struct usb_string strings[] = { { .s = "Android Accessory Interface" }, {} };
	struct usb_gadget_strings en = { .language = 0x409, .strings = strings };
	struct usb_gadget_strings *tables[] = { &en, NULL };
	struct usb_string *s;
	struct usb_ep *ep_in, *ep_out;
	int ret, i;

	if (dev->rx.req)
		return -EBUSY;
	ret = usb_interface_id(c, f);
	if (ret < 0)
		return ret;
	dev->interface = intf.bInterfaceNumber = ret;
	s = usb_gstrings_attach(c->cdev, tables, 1);
	if (IS_ERR(s))
		return PTR_ERR(s);
	intf.iInterface = s[0].id;
	out.bEndpointAddress = USB_DIR_OUT;
	ep_in = usb_ep_autoconfig(c->cdev->gadget, &in);
	ep_out = usb_ep_autoconfig(c->cdev->gadget, &out);
	if (!ep_in || !ep_out)
		return -ENODEV;
	ret = acc_alloc_req(&dev->rx, ep_out);
	if (ret)
		return ret;
	for (i = 0; i < ACC_TX_COUNT; i++) {
		ret = acc_alloc_req(&dev->tx[i], ep_in);
		if (ret)
			goto fail;
	}
	hs_in = ss_in = in;
	hs_out = ss_out = out;
	hs_in.wMaxPacketSize = hs_out.wMaxPacketSize = cpu_to_le16(512);
	ss_in.wMaxPacketSize = ss_out.wMaxPacketSize = cpu_to_le16(1024);
	ret = usb_assign_descriptors(f, fs, hs, ss, ss);
	if (ret)
		goto fail;
	spin_lock_irq(&dev->lock);
	dev->start_requested = false;
	spin_unlock_irq(&dev->lock);
	return 0;
fail:
	acc_free_requests(dev);
	return ret;
}

static void acc_unbind(struct usb_configuration *c, struct usb_function *f)
{
	/* Disable drains the UDC; completion stores its result outside req. */
	acc_disable(f);
	acc_free_requests(to_acc(f->fi));
	usb_free_all_descriptors(f);
}

static void acc_free(struct usb_function *f)
{
	kfree(f);
}

static struct usb_function *acc_alloc(struct usb_function_instance *fi)
{
	struct usb_function *f = kzalloc_obj(*f);

	if (!f)
		return ERR_PTR(-ENOMEM);
	f->name = fi->fd->name;
	f->bind = acc_bind;
	f->unbind = acc_unbind;
	f->set_alt = acc_set_alt;
	f->disable = acc_disable;
	f->free_func = acc_free;
	return f;
}

static void acc_item_release(struct config_item *item)
{
	usb_put_function_instance(container_of(to_config_group(item),
					       struct usb_function_instance, group));
}

static const struct configfs_item_operations acc_item_ops = {
	.release = acc_item_release,
};

static const struct config_item_type acc_func_type = {
	.ct_item_ops = &acc_item_ops,
	.ct_owner = THIS_MODULE,
};

static void acc_free_inst(struct usb_function_instance *fi)
{
	struct acc_dev *dev = to_acc(fi);

	spin_lock_irq(&dev->lock);
	dev->dead = true;
	dev->disconnected = true;
	spin_unlock_irq(&dev->lock);
	wake_up_all(&dev->wait);
	cancel_delayed_work_sync(&dev->events);
	misc_deregister(&dev->misc);
	atomic_set(&acc_claimed, 0);
	kref_put(&dev->ref, acc_destroy);
}

static struct usb_function_instance *acc_alloc_inst(void)
{
	struct acc_dev *dev;
	int i, ret;

	if (atomic_xchg(&acc_claimed, 1))
		return ERR_PTR(-EBUSY);
	dev = kzalloc_obj(*dev);
	if (!dev) {
		atomic_set(&acc_claimed, 0);
		return ERR_PTR(-ENOMEM);
	}
	kref_init(&dev->ref);
	spin_lock_init(&dev->lock);
	init_waitqueue_head(&dev->wait);
	mutex_init(&dev->read_lock);
	mutex_init(&dev->write_lock);
	init_completion(&dev->rx.done);
	for (i = 0; i < ACC_TX_COUNT; i++) {
		init_completion(&dev->tx[i].done);
		complete(&dev->tx[i].done);
	}
	INIT_DELAYED_WORK(&dev->events, acc_events);
	dev->fi.free_func_inst = acc_free_inst;
	config_group_init_type_name(&dev->fi.group, "", &acc_func_type);
	dev->misc.minor = MISC_DYNAMIC_MINOR;
	dev->misc.name = "usb_accessory";
	dev->misc.fops = &acc_fops;
	ret = misc_register(&dev->misc);
	if (ret) {
		atomic_set(&acc_claimed, 0);
		kfree(dev);
		return ERR_PTR(ret);
	}
	return &dev->fi;
}

DECLARE_USB_FUNCTION_INIT(accessory, acc_alloc_inst, acc_alloc);
MODULE_DESCRIPTION("Android Open Accessory gadget");
MODULE_LICENSE("GPL");
