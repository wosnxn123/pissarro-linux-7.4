/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _PISSARRO_RADIO_MEMORY_H
#define _PISSARRO_RADIO_MEMORY_H

/* The three windows have different owners. Only the two firmware windows
 * go through EMI MPU here. The Wi-Fi DMA pool is owned by reserved_mem.
 */
#define PISSARRO_CONN_SIZE 0x780000U
#define PISSARRO_GPS_SIZE  0x100000U
#define PISSARRO_WIFI_SIZE 0xf20000U

enum radio_window { RADIO_CONN, RADIO_GPS, RADIO_WIFI };

#ifdef __KERNEL__
int pissarro_coant_vote(bool enable);
#endif

static inline int radio_window_valid(enum radio_window id, unsigned long long start,
				     unsigned long long size)
{
	if (id == RADIO_CONN)
		return size == PISSARRO_CONN_SIZE && !(start & 0xfffff) &&
			start >= 0x50000000 && start <= 0x90000000 - PISSARRO_CONN_SIZE;
	if (id == RADIO_GPS)
		return size == PISSARRO_GPS_SIZE && !(start & 0xfffff) &&
			start >= 0x40000000 && start <= 0xc0000000 - PISSARRO_GPS_SIZE;
	return id == RADIO_WIFI && size == PISSARRO_WIFI_SIZE && !(start & 0xffffff) &&
		start >= 0x40000000 && start <= 0xc0000000 - PISSARRO_WIFI_SIZE;
}

/* MT6877 EMI MPU: two banks of eight three-bit domain permissions.
 * Leave all domains forbidden (5) except AP, CONN and the CONN SCP path.
 */
static inline unsigned int radio_emi_permissions(enum radio_window id, unsigned int bank)
{
	unsigned int deny = 0xb6db6dU;

	if (bank || (id != RADIO_CONN && id != RADIO_GPS))
		return deny;
	deny &= ~((7U << 0) | (7U << 6));
	if (id == RADIO_CONN)
		deny &= ~(7U << 9);
	return deny;
}

static inline int radio_conn_range(unsigned int off, unsigned int bytes)
{
	return bytes && off < PISSARRO_CONN_SIZE && bytes <= PISSARRO_CONN_SIZE - off;
}
#endif
