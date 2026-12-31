/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PISSARRO_GAUGE_DATA_H
#define PISSARRO_GAUGE_DATA_H

/* AltManufacturerAccess covers registers 0x3e..0x61. The checksum covers
 * the command and payload, not the unused space before the last two bytes.
 */
#define PISSARRO_MAC_BYTES 36
#define PISSARRO_DEVICE_NAME 0x4a
#define PISSARRO_DASTATUS1 0x71

/* Rely reports Temperature() in 0.1 C relative to 273.0 K. Raw zero
 * and the uninitialized all-ones word are not valid pack readings.
 */
static inline int pissarro_pack_deci_c(int raw, int *value)
{
	if (raw <= 0 || raw >= 0xffff)
		return 0;
	*value = raw - 2730;
	return 1;
}

static inline int pissarro_mac_valid(const unsigned char *frame, unsigned int cmd,
				    unsigned int need)
{
	unsigned int len = frame[35], sum = frame[34], i;

	if (len < 4 || len > PISSARRO_MAC_BYTES || len - 4 < need ||
	    frame[0] != cmd || frame[1] != 0)
		return 0;
	for (i = 0; i < len - 2; i++)
		sum += frame[i];
	return (sum & 0xff) == 0xff;
}

static inline int pissarro_cells(const char *name)
{
	if (!strncasecmp(name, "bq27z561", 8) || !strncasecmp(name, "nfg1000a", 8) ||
	    !strncasecmp(name, "nfg1000b", 8))
		return 1;
	if (!strncasecmp(name, "bq28z610", 8))
		return 2;
	return 0;
}

/* The Xiaomi two-cell ABI uses twice the higher cell voltage. */
static inline int pissarro_pack_uv(const unsigned char *cells)
{
	int first = cells[0] | (cells[1] << 8);
	int second = cells[2] | (cells[3] << 8);

	if (!first || !second || first == 0xffff || second == 0xffff)
		return 0;
	return (first > second ? first : second) * 2000;
}
#endif
