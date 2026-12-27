/* SPDX-License-Identifier: GPL-2.0-only */
/* Include after fail() in the CI initramfs. No motor or ROM image required. */
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include "linux/drivers/input/misc/aw8697_k16.h"

static void haptic_checksum(unsigned char *blob, size_t len)
{
	unsigned int sum = 0;

	for (size_t i = 2; i < len; i++)
		sum += blob[i];
	blob[0] = sum >> 8;
	blob[1] = sum;
}

static void check_haptic(void)
{
	/* Eleven one-byte ranges at RAM base 0x800, not actual motor data. */
	unsigned char blob[4 + 1 + 11 * 4 + 11] = { [2] = 8, [4] = 1 };
	unsigned char fifo[6];
	short data[3] = { 4 };

	for (unsigned int i = 0; i < 11; i++) {
		unsigned char *entry = blob + 5 + 4 * i;

		entry[0] = entry[2] = 8;
		entry[1] = entry[3] = 45 + i;
	}
	haptic_checksum(blob, sizeof(blob));
	if (k16_ram_base(blob, sizeof(blob), false) != 0x800 ||
	    k16_ram_base(blob, sizeof(blob), true) != 0x800 ||
	    k16_ram_base(blob, 4, true))
		fail("Awinic RAM image geometry");
	blob[0] ^= 1;
	if (k16_ram_base(blob, sizeof(blob), true))
		fail("Awinic accepted damaged checksum");
	blob[48]++;
	haptic_checksum(blob, sizeof(blob));
	if (k16_ram_base(blob, sizeof(blob), false))
		fail("Awinic accepted out-of-range loop waveform");
	blob[48]--;
	blob[6] -= 4;
	haptic_checksum(blob, sizeof(blob));
	if (k16_ram_base(blob, sizeof(blob), true))
		fail("Awinic accepted missing loop slot");
	if (k16_fifo_config(fifo, 0x800, false) != 6 ||
	    memcmp(fifo, (unsigned char[]){ 8, 0, 2, 0, 6, 0 }, 6) ||
	    k16_fifo_config(fifo, 0x820, true) != 5 ||
	    memcmp(fifo, (unsigned char[]){ 8, 0x20, 0x46, 0x10, 0x18 }, 5))
		fail("Awinic FIFO packing or refill threshold");
	if (k16_strength(0x3fff) != 30 || k16_strength(0x4000) != 30 ||
	    k16_strength(0x5fff) != 64 || k16_strength(0xffff) != 128)
		fail("Awinic Xiaomi gain curve");
	k16_timing(data, false);
	if (data[1] || data[2] != 28)
		fail("Awinic RAM FF_CUSTOM timing");
	data[0] = 12;
	k16_timing(data, false);
	if (data[1] != 25 || data[2] != 25000)
		fail("AW8697 total-ms FF_CUSTOM response");
	k16_timing(data, true);
	if (data[1] != 30 || data[2])
		fail("AW86927 RTP FF_CUSTOM response");
	data[0] = 196;
	k16_timing(data, false);
	if (data[1] != 30 || data[2] || k16_rtp_name(9) || k16_rtp_name(197) ||
	    k16_rtp_name(-1) || strcmp(k16_rtp_name(10), "aw8697_rtp_1.bin") ||
	    strcmp(k16_rtp_name(157), "FOD_Motion_Triang_RTP.bin") ||
	    strcmp(k16_rtp_name(196), "keyboard_linear_up_rtp.bin"))
		fail("Awinic RTP effect mapping or raw stream boundary");
	puts("K16 haptic: both RAM/FIFO layouts, firmware bounds and Xiaomi FF protocol passed");
}
