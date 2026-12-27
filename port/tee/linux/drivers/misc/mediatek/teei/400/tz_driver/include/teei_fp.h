/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PISSARRO_TEEI_FP_H
#define PISSARRO_TEEI_FP_H

#include <linux/uaccess.h>
#include <tee_client_api.h>

#define UTOS_FP_COMMAND 1

/* Pointers refer only to permanent in-kernel TA descriptors. No fallback
 * vendor: an absent or unrecognized sensor cannot select a trusted app.
 */
extern struct TEEC_UUID *utos_fp_ta;

static inline int utos_fp_copy_uuid(void __user *out)
{
	const struct TEEC_UUID *uuid = READ_ONCE(utos_fp_ta);

	if (!uuid)
		return -ENODEV;
	return copy_to_user(out, uuid, sizeof(*uuid)) ? -EFAULT : 0;
}

#endif
