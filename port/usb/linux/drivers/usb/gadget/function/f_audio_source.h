/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __USB_GADGET_F_AUDIO_SOURCE_H
#define __USB_GADGET_F_AUDIO_SOURCE_H

struct device;
struct usb_function_instance;

int audio_source_create_device(struct usb_function_instance *fi,
			       struct device *parent, int gadget_id);

#endif
