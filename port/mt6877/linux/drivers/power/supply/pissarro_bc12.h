/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PISSARRO_BC12_H
#define PISSARRO_BC12_H

/* Rely drivers/power/supply/xiaomi_pissarro/xmusb350.c: charger_type_table.
 * Register 0x13 is little endian. Do not accept the I350 test-mode ID.
 */
static inline const char *pissarro_detector(const unsigned char *id, int len)
{
	if (len != 4)
		return 0;
	if (id[0] == 'I' && id[1] == '3' && id[2] == '5' && id[3] == '0')
		return "I350";
	if (id[0] == 'X' && id[1] == 'M' && id[2] == '3' && id[3] == '5')
		return "XMUSB350";
	return 0;
}

enum pissarro_source {
	PISSARRO_NONE,
	PISSARRO_UNCLASSIFIED,
	PISSARRO_SDP,
	PISSARRO_CDP,
	PISSARRO_FLOAT,
	PISSARRO_DCP,
	PISSARRO_PD,
	PISSARRO_PD_DATA,
};

/* Two VBUS samples bracket the I2C transaction. Register 0x11 is a pair
 * of bytes (charger type, error), not MT6360 USB_STATUS1[6:4].
 */
static inline enum pissarro_source pissarro_source_type(int before, int after,
						       const unsigned char *data, int len)
{
	if (!after)
		return PISSARRO_NONE;
	if (before != 1 || after != 1 || len != 2 || data[1])
		return PISSARRO_UNCLASSIFIED;
	switch (data[0]) {
	case 0x02:
		return PISSARRO_FLOAT;
	case 0x03:
		return PISSARRO_SDP;
	case 0x04:
		return PISSARRO_CDP;
	case 0x01: /* OCP */
	case 0x05: /* DCP */
	case 0x06: case 0x07: case 0x08: case 0x09: case 0x0a: case 0x0b:
	case 0x10: /* HVDCP, not an instruction to negotiate higher voltage */
		return PISSARRO_DCP;
	case 0x0c:
		return PISSARRO_PD;
	case 0x0d:
		return PISSARRO_PD_DATA;
	default:
		return PISSARRO_UNCLASSIFIED;
	}
}

static inline int pissarro_data_cable(enum pissarro_source source)
{
	return source == PISSARRO_SDP || source == PISSARRO_CDP || source == PISSARRO_PD_DATA;
}

#endif
