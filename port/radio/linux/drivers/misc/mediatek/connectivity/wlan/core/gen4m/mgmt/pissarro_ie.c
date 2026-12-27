// SPDX-License-Identifier: GPL-2.0-only
#include "precomp.h"
#include "pissarro_ie.h"

u_int8_t wextSrchDesiredWPAIE(uint8_t *ies, int32_t len, uint8_t id, uint8_t **out)
{
	static const uint8_t wpa[] = { 0x00, 0x50, 0xf2, 0x01 };

	*out = pissarro_ie(ies, len, id, id == ELEM_ID_VENDOR ? wpa : NULL);
	return *out != NULL;
}

#if CFG_SUPPORT_WPS
u_int8_t wextSrchDesiredWPSIE(uint8_t *ies, int32_t len, uint8_t id, uint8_t **out)
{
	static const uint8_t wps[] = { 0x00, 0x50, 0xf2, 0x04 };

	*out = pissarro_ie(ies, len, id, id == ELEM_ID_VENDOR ? wps : NULL);
	return *out != NULL;
}
#endif

u_int8_t wextSrchDesiredWAPIIE(uint8_t *ies, int32_t len, uint8_t **out)
{
	*out = pissarro_ie(ies, len, ELEM_ID_WAPI, NULL);
	return *out != NULL;
}

#if CFG_SUPPORT_PASSPOINT
u_int8_t wextSrchDesiredHS20IE(uint8_t *ies, int32_t len, uint8_t **out)
{
	static const uint8_t hs20[] = { 0x50, 0x6f, 0x9a, 0x10 };

	*out = pissarro_ie(ies, len, ELEM_ID_VENDOR, hs20);
	return *out != NULL;
}
#endif
