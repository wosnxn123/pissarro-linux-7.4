// SPDX-License-Identifier: GPL-2.0
/*
 * Android Open Accessory 2.0 audio source
 * Based on the Android USB audio source, Copyright (C) 2012 Google, Inc.
 *
 * The phone plays PCM into a single synchronous UAC1 IN endpoint. Unlike
 * configurable UAC1 there is no capture, feedback, mixer or pitch control.
 */
#include <linux/configfs.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <linux/usb/audio.h>
#include <linux/usb/composite.h>
#include <linux/wait.h>
#include <sound/core.h>
#include <sound/pcm.h>

#include "f_audio_source.h"

#define SOURCE_RATE		44100
#define FRAME_BYTES		4
#define PACKETS_PER_SEC		1000
#define MAX_PACKET		(DIV_ROUND_UP(SOURCE_RATE, PACKETS_PER_SEC) * FRAME_BYTES)
#define REQUESTS		4

struct source_instance {
	struct usb_function_instance fi;
	struct device *dev;
	int card_number;
	bool linked;
};

/* Owned by the card, not the USB function: ALSA fds may outlive unbind. */
struct source_pcm {
	struct snd_pcm_substream *ss;
	snd_pcm_uframes_t pos;
	bool running;
};

struct audio_source {
	struct usb_function func;
	struct snd_card *card;
	struct usb_ep *in;
	u8 control_id;
	u8 stream_id;

	/* Serializes completions with queue priming and stopping. */
	spinlock_t lock;
	struct list_head idle;
	wait_queue_head_t drained;
	unsigned int pending;
	unsigned int residue;
	bool enabled;
};

static inline struct source_instance *to_instance(struct usb_function_instance *fi)
{
	return container_of(fi, struct source_instance, fi);
}

static inline struct audio_source *to_source(struct usb_function *f)
{
	return container_of(f, struct audio_source, func);
}

/* Android's PCM address is valid from successful bind through unbind. */
static ssize_t source_address(struct source_instance *inst, char *buf)
{
	int card = READ_ONCE(inst->card_number);

	return sysfs_emit(buf, "%d %d\n", card, card < 0 ? -1 : 0);
}

static ssize_t pcm_show(struct device *dev, struct device_attribute *attr,
			char *buf)
{
	return source_address(dev_get_drvdata(dev), buf);
}
static DEVICE_ATTR_RO(pcm);

static struct attribute *source_attrs[] = {
	&dev_attr_pcm.attr,
	NULL,
};
ATTRIBUTE_GROUPS(source);

int audio_source_create_device(struct usb_function_instance *fi,
			       struct device *parent, int gadget_id)
{
	struct source_instance *inst = to_instance(fi);
	struct device *dev;
	char name[32];

	/* One legacy address per gadget. Configfs serializes function creation. */
	if (gadget_id)
		snprintf(name, sizeof(name), "f_audio_source%d", gadget_id);
	else
		strscpy(name, "f_audio_source");
	dev = device_find_child_by_name(parent, name);
	if (dev) {
		put_device(dev);
		return -EBUSY;
	}
	dev = device_create_with_groups(parent->class, parent, 0, inst,
					source_groups, "%s", name);
	if (IS_ERR(dev))
		return PTR_ERR(dev);
	inst->dev = dev;
	return 0;
}

static struct source_instance *item_to_instance(struct config_item *item)
{
	return container_of(to_config_group(item), struct source_instance, fi.group);
}

static ssize_t source_pcm_show(struct config_item *item, char *buf)
{
	return source_address(item_to_instance(item), buf);
}
CONFIGFS_ATTR_RO(source_, pcm);

static struct configfs_attribute *source_config_attrs[] = {
	&source_attr_pcm,
	NULL,
};

static void source_release(struct config_item *item)
{
	usb_put_function_instance(&item_to_instance(item)->fi);
}

static const struct configfs_item_operations source_item_ops = {
	.release = source_release,
};

static const struct config_item_type source_type = {
	.ct_owner = THIS_MODULE,
	.ct_item_ops = &source_item_ops,
	.ct_attrs = source_config_attrs,
};

static void source_free_inst(struct usb_function_instance *fi)
{
	struct source_instance *inst = to_instance(fi);

	if (inst->dev)
		device_unregister(inst->dev);
	kfree(inst);
}

static struct usb_function_instance *source_alloc_inst(void)
{
	struct source_instance *inst = kzalloc_obj(*inst);

	if (!inst)
		return ERR_PTR(-ENOMEM);
	inst->card_number = -1;
	inst->fi.free_func_inst = source_free_inst;
	config_group_init_type_name(&inst->fi.group, "", &source_type);
	return &inst->fi;
}

static const struct snd_pcm_hardware source_hw = {
	.info = SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_BLOCK_TRANSFER |
		SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID | SNDRV_PCM_INFO_BATCH,
	.formats = SNDRV_PCM_FMTBIT_S16_LE,
	.rates = SNDRV_PCM_RATE_44100,
	.rate_min = SOURCE_RATE,
	.rate_max = SOURCE_RATE,
	.channels_min = 2,
	.channels_max = 2,
	.buffer_bytes_max = 1024 * 1024,
	.period_bytes_min = 64,
	.period_bytes_max = 512 * 1024,
	.periods_min = 2,
	.periods_max = 1024,
};

static int source_open(struct snd_pcm_substream *ss)
{
	struct snd_pcm_runtime *rt = ss->runtime;
	int ret;

	rt->hw = source_hw;
	ret = snd_pcm_hw_constraint_integer(rt, SNDRV_PCM_HW_PARAM_PERIODS);
	if (ret < 0)
		return ret;
	/* A single USB packet must never alias a complete ring revolution. */
	return snd_pcm_hw_constraint_minmax(rt, SNDRV_PCM_HW_PARAM_BUFFER_BYTES,
					   2 * MAX_PACKET, source_hw.buffer_bytes_max);
}

static int source_close(struct snd_pcm_substream *ss)
{
	struct source_pcm *pcm = snd_pcm_substream_chip(ss);
	unsigned long flags;

	/* Synchronize with the last reader before ALSA detaches the runtime. */
	snd_pcm_stream_lock_irqsave(ss, flags);
	pcm->running = false;
	snd_pcm_stream_unlock_irqrestore(ss, flags);
	return 0;
}

static int source_prepare(struct snd_pcm_substream *ss)
{
	struct source_pcm *pcm = snd_pcm_substream_chip(ss);

	pcm->pos = 0;
	return 0;
}

static int source_trigger(struct snd_pcm_substream *ss, int cmd)
{
	struct source_pcm *pcm = snd_pcm_substream_chip(ss);

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
		pcm->running = true;
		return 0;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
		pcm->running = false;
		return 0;
	default:
		return -EINVAL;
	}
}

static snd_pcm_uframes_t source_pointer(struct snd_pcm_substream *ss)
{
	struct source_pcm *pcm = snd_pcm_substream_chip(ss);

	return pcm->pos;
}

static const struct snd_pcm_ops source_ops = {
	.open = source_open,
	.close = source_close,
	.ioctl = snd_pcm_lib_ioctl,
	.prepare = source_prepare,
	.trigger = source_trigger,
	.pointer = source_pointer,
};

static int source_register_card(struct audio_source *src, struct device *parent)
{
	struct source_pcm *playback;
	struct snd_card *card;
	struct snd_pcm *pcm;
	int ret;

	ret = snd_card_new(parent, -1, NULL, THIS_MODULE, sizeof(*playback), &card);
	if (ret < 0)
		return ret;
	strscpy(card->driver, "audio_source");
	strscpy(card->shortname, card->driver);
	strscpy(card->longname, "USB accessory audio source");

	ret = snd_pcm_new(card, "USB audio source", 0, 1, 0, &pcm);
	if (ret < 0)
		goto fail;
	strscpy(pcm->name, "USB gadget audio");
	playback = card->private_data;
	playback->ss = pcm->streams[SNDRV_PCM_STREAM_PLAYBACK].substream;
	pcm->private_data = playback;
	snd_pcm_set_ops(pcm, SNDRV_PCM_STREAM_PLAYBACK, &source_ops);
	ret = snd_pcm_set_managed_buffer_all(pcm, SNDRV_DMA_TYPE_VMALLOC, NULL, 0, 0);
	if (ret < 0)
		goto fail;
	ret = snd_card_register(card);
	if (ret < 0)
		goto fail;
	src->card = card;
	WRITE_ONCE(to_instance(src->func.fi)->card_number, card->number);
	return 0;
fail:
	snd_card_free(card);
	return ret;
}

/* Caller holds the stream lock; trigger and pointer never take src->lock. */
static unsigned int source_copy(struct source_pcm *pcm, void *dst, unsigned int frames)
{
	struct snd_pcm_runtime *rt = pcm->ss->runtime;
	snd_pcm_sframes_t available, unreported;
	unsigned int count, first;

	/* ALSA's published pointer can lag our DMA position by part of a period. */
	unreported = pcm->pos - rt->status->hw_ptr % rt->buffer_size;
	if (unreported < 0)
		unreported += rt->buffer_size;
	available = snd_pcm_playback_hw_avail(rt) - unreported;
	count = clamp_t(snd_pcm_sframes_t, available, 0, frames);
	first = min_t(unsigned int, count, rt->buffer_size - pcm->pos);
	memcpy(dst, rt->dma_area + pcm->pos * FRAME_BYTES, first * FRAME_BYTES);
	if (first < count)
		memcpy(dst + first * FRAME_BYTES, rt->dma_area,
		       (count - first) * FRAME_BYTES);
	return count;
}

static void source_xrun(struct audio_source *src)
{
	struct source_pcm *pcm = src->card->private_data;
	unsigned long flags;

	snd_pcm_stream_lock_irqsave(pcm->ss, flags);
	if (pcm->running)
		snd_pcm_stop(pcm->ss, SNDRV_PCM_STATE_XRUN);
	snd_pcm_stream_unlock_irqrestore(pcm->ss, flags);
}

/* The USB service interval is the clock, not the latency of the callback. */
static int source_queue(struct audio_source *src, struct usb_request *req)
{
	struct source_pcm *pcm = src->card->private_data;
	unsigned int frames, copied = 0;
	int ret;

	lockdep_assert_held(&src->lock);
	src->residue += SOURCE_RATE;
	frames = src->residue / PACKETS_PER_SEC;
	src->residue %= PACKETS_PER_SEC;
	req->length = frames * FRAME_BYTES;

	snd_pcm_stream_lock(pcm->ss);
	if (pcm->running)
		copied = source_copy(pcm, req->buf, frames);
	/* Never replay an old request or expose unwritten PCM on underrun. */
	if (copied < frames)
		memset(req->buf + copied * FRAME_BYTES, 0, (frames - copied) * FRAME_BYTES);

	ret = usb_ep_queue(src->in, req, GFP_ATOMIC);
	if (!ret) {
		src->pending++;
		if (pcm->running) {
			struct snd_pcm_runtime *rt = pcm->ss->runtime;

			pcm->pos = (pcm->pos + frames) % rt->buffer_size;
			if (pcm->pos % rt->period_size < frames || copied < frames)
				snd_pcm_period_elapsed_under_stream_lock(pcm->ss);
		}
	} else {
		list_add_tail(&req->list, &src->idle);
		if (pcm->running)
			snd_pcm_stop(pcm->ss, SNDRV_PCM_STATE_XRUN);
	}
	snd_pcm_stream_unlock(pcm->ss);
	return ret;
}

static void source_complete(struct usb_ep *ep, struct usb_request *req)
{
	struct audio_source *src = req->context;
	unsigned long flags;

	spin_lock_irqsave(&src->lock, flags);
	src->pending--;
	/* A missed isochronous slot is not retried; queue the next interval. */
	if (src->enabled && req->status != -ESHUTDOWN && req->status != -ECONNRESET)
		source_queue(src, req);
	else
		list_add_tail(&req->list, &src->idle);
	if (!src->pending)
		wake_up(&src->drained);
	spin_unlock_irqrestore(&src->lock, flags);
}

static void source_disable(struct usb_function *f)
{
	struct audio_source *src = to_source(f);
	unsigned long flags;
	bool enabled;

	spin_lock_irqsave(&src->lock, flags);
	enabled = src->enabled;
	src->enabled = false;
	spin_unlock_irqrestore(&src->lock, flags);
	if (enabled) {
		usb_ep_disable(src->in);
		source_xrun(src);
	}
}

static int source_get_alt(struct usb_function *f, unsigned int intf)
{
	struct audio_source *src = to_source(f);

	if (intf == src->control_id)
		return 0;
	if (intf != src->stream_id)
		return -EINVAL;
	return src->enabled;
}

static int source_set_alt(struct usb_function *f, unsigned int intf, unsigned int alt)
{
	struct audio_source *src = to_source(f);
	struct usb_request *req;
	unsigned long flags;
	int ret;

	if (intf == src->control_id)
		return alt ? -EINVAL : 0;
	if (intf != src->stream_id || alt > 1)
		return -EINVAL;

	/* SET_INTERFACE to the current alternate setting also resets the EP. */
	source_disable(f);
	if (!alt)
		return 0;
	ret = config_ep_by_speed_and_alt(f->config->cdev->gadget, f, src->in, 1);
	if (ret)
		return ret;
	ret = usb_ep_enable(src->in);
	if (ret)
		return ret;

	spin_lock_irqsave(&src->lock, flags);
	src->enabled = true;
	src->residue = 0;
	while (!list_empty(&src->idle)) {
		req = list_first_entry(&src->idle, struct usb_request, list);
		list_del_init(&req->list);
		ret = source_queue(src, req);
		if (ret)
			break;
	}
	spin_unlock_irqrestore(&src->lock, flags);
	if (ret)
		source_disable(f);
	return ret;
}

static void source_set_rate_complete(struct usb_ep *ep, struct usb_request *req)
{
	if (!req->status && (req->actual != 3 || get_unaligned_le24(req->buf) != SOURCE_RATE))
		usb_ep_set_halt(ep);
}

static int source_setup(struct usb_function *f, const struct usb_ctrlrequest *ctrl)
{
	struct usb_composite_dev *cdev = f->config->cdev;
	struct usb_request *req = cdev->req;
	u16 len = le16_to_cpu(ctrl->wLength);

	if (le16_to_cpu(ctrl->wIndex) != to_source(f)->in->address ||
	    le16_to_cpu(ctrl->wValue) != (UAC_EP_CS_ATTR_SAMPLE_RATE << 8))
		return -EOPNOTSUPP;

	switch (ctrl->bRequestType) {
	case USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_ENDPOINT:
		switch (ctrl->bRequest) {
		case UAC_GET_CUR:
		case UAC_GET_MIN:
		case UAC_GET_MAX:
		case UAC_GET_RES:
			put_unaligned_le24(SOURCE_RATE, req->buf);
			req->length = min_t(u16, len, 3);
			break;
		default:
			return -EOPNOTSUPP;
		}
		break;
	case USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_ENDPOINT:
		if (ctrl->bRequest != UAC_SET_CUR || len != 3)
			return -EOPNOTSUPP;
		req->length = 3;
		req->complete = source_set_rate_complete;
		break;
	default:
		return -EOPNOTSUPP;
	}
	return usb_ep_queue(cdev->gadget->ep0, req, GFP_ATOMIC);
}

DECLARE_UAC_AC_HEADER_DESCRIPTOR(1);
DECLARE_UAC_FORMAT_TYPE_I_DISCRETE_DESC(1);

/* Build per bind: neither interface IDs nor endpoint numbers are global. */
static int source_descriptors(struct audio_source *src, struct usb_gadget *gadget)
{
	struct usb_interface_descriptor ac = {
		.bLength = USB_DT_INTERFACE_SIZE,
		.bDescriptorType = USB_DT_INTERFACE,
		.bInterfaceNumber = src->control_id,
		.bInterfaceClass = USB_CLASS_AUDIO,
		.bInterfaceSubClass = USB_SUBCLASS_AUDIOCONTROL,
	};
	struct uac1_ac_header_descriptor_1 header = {
		.bLength = UAC_DT_AC_HEADER_SIZE(1),
		.bDescriptorType = USB_DT_CS_INTERFACE,
		.bDescriptorSubtype = UAC_HEADER,
		.bcdADC = cpu_to_le16(0x0100),
		.wTotalLength = cpu_to_le16(UAC_DT_AC_HEADER_SIZE(1) +
					    UAC_DT_INPUT_TERMINAL_SIZE +
					    UAC_DT_OUTPUT_TERMINAL_SIZE),
		.bInCollection = 1,
		.baInterfaceNr = { src->stream_id },
	};
	struct uac_input_terminal_descriptor input = {
		.bLength = UAC_DT_INPUT_TERMINAL_SIZE,
		.bDescriptorType = USB_DT_CS_INTERFACE,
		.bDescriptorSubtype = UAC_INPUT_TERMINAL,
		.bTerminalID = 1,
		.wTerminalType = cpu_to_le16(UAC_INPUT_TERMINAL_MICROPHONE),
		.bNrChannels = 2,
		.wChannelConfig = cpu_to_le16(3),
	};
	struct uac1_output_terminal_descriptor output = {
		.bLength = UAC_DT_OUTPUT_TERMINAL_SIZE,
		.bDescriptorType = USB_DT_CS_INTERFACE,
		.bDescriptorSubtype = UAC_OUTPUT_TERMINAL,
		.bTerminalID = 2,
		.wTerminalType = cpu_to_le16(UAC_TERMINAL_STREAMING),
		.bSourceID = 1,
	};
	struct usb_interface_descriptor alt0 = {
		.bLength = USB_DT_INTERFACE_SIZE,
		.bDescriptorType = USB_DT_INTERFACE,
		.bInterfaceNumber = src->stream_id,
		.bInterfaceClass = USB_CLASS_AUDIO,
		.bInterfaceSubClass = USB_SUBCLASS_AUDIOSTREAMING,
	};
	struct usb_interface_descriptor alt1 = alt0;
	struct uac1_as_header_descriptor stream = {
		.bLength = UAC_DT_AS_HEADER_SIZE,
		.bDescriptorType = USB_DT_CS_INTERFACE,
		.bDescriptorSubtype = UAC_AS_GENERAL,
		.bTerminalLink = 2,
		.bDelay = 1,
		.wFormatTag = cpu_to_le16(UAC_FORMAT_TYPE_I_PCM),
	};
	struct uac_format_type_i_discrete_descriptor_1 format = {
		.bLength = UAC_FORMAT_TYPE_I_DISCRETE_DESC_SIZE(1),
		.bDescriptorType = USB_DT_CS_INTERFACE,
		.bDescriptorSubtype = UAC_FORMAT_TYPE,
		.bFormatType = UAC_FORMAT_TYPE_I,
		.bNrChannels = 2,
		.bSubframeSize = 2,
		.bBitResolution = 16,
		.bSamFreqType = 1,
	};
	struct usb_endpoint_descriptor fs_ep = {
		.bLength = USB_DT_ENDPOINT_AUDIO_SIZE,
		.bDescriptorType = USB_DT_ENDPOINT,
		.bEndpointAddress = USB_DIR_IN,
		.bmAttributes = USB_ENDPOINT_XFER_ISOC | USB_ENDPOINT_SYNC_SYNC,
		.wMaxPacketSize = cpu_to_le16(MAX_PACKET),
		.bInterval = 1,
	};
	struct usb_endpoint_descriptor hs_ep;
	struct usb_ss_ep_comp_descriptor companion = {
		.bLength = sizeof(companion),
		.bDescriptorType = USB_DT_SS_ENDPOINT_COMP,
		.wBytesPerInterval = cpu_to_le16(MAX_PACKET),
	};
	struct uac_iso_endpoint_descriptor iso = {
		.bLength = UAC_ISO_ENDPOINT_DESC_SIZE,
		.bDescriptorType = USB_DT_CS_ENDPOINT,
		.bDescriptorSubtype = UAC_EP_GENERAL,
		.bmAttributes = UAC_EP_CS_ATTR_SAMPLE_RATE,
	};
#define SOURCE_INTERFACES \
	(void *)&ac, (void *)&header, (void *)&input, (void *)&output, \
	(void *)&alt0, (void *)&alt1, (void *)&stream, (void *)&format
	struct usb_descriptor_header *fs[] = {
		SOURCE_INTERFACES, (void *)&fs_ep, (void *)&iso, NULL,
	};
	struct usb_descriptor_header *hs[] = {
		SOURCE_INTERFACES, (void *)&hs_ep, (void *)&iso, NULL,
	};
	struct usb_descriptor_header *ss[] = {
		SOURCE_INTERFACES, (void *)&hs_ep, (void *)&companion, (void *)&iso, NULL,
	};
#undef SOURCE_INTERFACES

	alt1.bAlternateSetting = 1;
	alt1.bNumEndpoints = 1;
	put_unaligned_le24(SOURCE_RATE, format.tSamFreq[0]);
	src->in = usb_ep_autoconfig(gadget, &fs_ep);
	if (!src->in)
		return -ENODEV;
	hs_ep = fs_ep;
	hs_ep.bInterval = 4; /* 8 microframes at HS and SS. */
	return usb_assign_descriptors(&src->func, fs, hs, ss, NULL);
}

static void source_free_requests(struct audio_source *src)
{
	struct usb_request *req, *tmp;

	list_for_each_entry_safe(req, tmp, &src->idle, list) {
		list_del(&req->list);
		kfree(req->buf);
		usb_ep_free_request(src->in, req);
	}
}

static int source_bind(struct usb_configuration *c, struct usb_function *f)
{
	struct audio_source *src = to_source(f);
	struct usb_gadget *gadget = c->cdev->gadget;
	struct usb_request *req;
	int i, ret;

	ret = usb_interface_id(c, f);
	if (ret < 0)
		return ret;
	src->control_id = ret;
	ret = usb_interface_id(c, f);
	if (ret < 0)
		return ret;
	src->stream_id = ret;
	ret = source_descriptors(src, gadget);
	if (ret)
		return ret;

	ret = -ENOMEM;
	for (i = 0; i < REQUESTS; i++) {
		req = usb_ep_alloc_request(src->in, GFP_KERNEL);
		if (!req)
			goto fail;
		list_add_tail(&req->list, &src->idle);
		req->buf = kmalloc(MAX_PACKET, GFP_KERNEL);
		if (!req->buf)
			goto fail;
		req->context = src;
		req->complete = source_complete;
	}
	ret = source_register_card(src, &gadget->dev);
	if (!ret)
		return 0;
fail:
	source_free_requests(src);
	usb_free_all_descriptors(f);
	return ret;
}

static void source_unbind(struct usb_configuration *c, struct usb_function *f)
{
	struct audio_source *src = to_source(f);

	WRITE_ONCE(to_instance(f->fi)->card_number, -1);
	source_disable(f);
	/* usb_ep_disable doesn't wait for completions already in progress. */
	spin_lock_irq(&src->lock);
	wait_event_lock_irq(src->drained, !src->pending, src->lock);
	spin_unlock_irq(&src->lock);
	source_free_requests(src);
	usb_free_all_descriptors(f);
	snd_card_free_when_closed(src->card);
	src->card = NULL;
	src->in = NULL;
}

static void source_free(struct usb_function *f)
{
	to_instance(f->fi)->linked = false;
	kfree(to_source(f));
}

static struct usb_function *source_alloc(struct usb_function_instance *fi)
{
	struct source_instance *inst = to_instance(fi);
	struct audio_source *src;

	/* Configfs holds the gadget lock across link/unlink. One address can
	 * refer to only one live card, even across multiple configurations.
	 */
	if (inst->linked)
		return ERR_PTR(-EBUSY);
	src = kzalloc_obj(*src);
	if (!src)
		return ERR_PTR(-ENOMEM);
	inst->linked = true;
	spin_lock_init(&src->lock);
	INIT_LIST_HEAD(&src->idle);
	init_waitqueue_head(&src->drained);
	src->func.name = "audio_source";
	src->func.bind = source_bind;
	src->func.unbind = source_unbind;
	src->func.set_alt = source_set_alt;
	src->func.get_alt = source_get_alt;
	src->func.setup = source_setup;
	src->func.disable = source_disable;
	src->func.free_func = source_free;
	return &src->func;
}

DECLARE_USB_FUNCTION_INIT(audio_source, source_alloc_inst, source_alloc);
MODULE_DESCRIPTION("Android Open Accessory USB audio source");
MODULE_LICENSE("GPL");
