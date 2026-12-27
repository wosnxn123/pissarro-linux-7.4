/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PISSARRO_WIFI_IE_H
#define PISSARRO_WIFI_IE_H

#ifdef __KERNEL__
#include <linux/string.h>
#else
#include <string.h>
#endif

/* Android still uses the gen4m OUI selectors with cfg80211. Do not enable
 * WEXT or let an incomplete element advance beyond the supplied buffer.
 */
static inline unsigned char *pissarro_ie(unsigned char *pos, int left,
					unsigned char id, const unsigned char *oui)
{
	while (pos && left >= 2) {
		int size = 2 + pos[1];

		if (size > left)
			return NULL;
		if (pos[0] == id && (!oui || (size >= 6 && !memcmp(pos + 2, oui, 4))))
			return pos;
		pos += size;
		left -= size;
	}
	return NULL;
}
#endif
