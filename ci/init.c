// SPDX-License-Identifier: GPL-2.0-only
/* CI initramfs only. No phone partitions or firmware are attached. */
#include <errno.h>
#include <fcntl.h>
#include <linux/android/binder.h>
#include <linux/dm-ioctl.h>
#include <linux/rtc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "device_node.h"
#include "../port/audio/linux/sound/soc/mediatek/mt6877/mtkaif.h"
#include "../port/mt6877/linux/include/linux/soc/mediatek/mt6877-k16.h"
#include "../port/mt6877/linux/include/linux/soc/mediatek/pissarro-restart.h"
#include "../port/touch/linux/drivers/input/touchscreen/goodix_gt9896_protocol.h"
#include "../port/mt6877/linux/drivers/phy/mediatek/phy-mt6877-session.h"
#include "../port/mt6877/linux/drivers/power/supply/pissarro_bc12.h"
#include "../port/mt6877/linux/drivers/power/supply/pissarro_gauge_data.h"
#include "../port/mt6877/linux/drivers/rtc/pissarro-rtc.h"
#include "../port/mt6877/linux/drivers/thermal/mediatek/mt6877_lvts_cal.h"
#include "../port/mt6877/linux/drivers/thermal/mediatek/mt6877_pmic_cal.h"
#include "../port/mt6877/linux/drivers/thermal/mediatek/pissarro_charger_cal.h"
#include "../port/radio/linux/drivers/misc/mediatek/connectivity/common/mt6635_temp.h"

static void fail(const char *message)
{
	perror(message);
	reboot(RB_POWER_OFF);
	_exit(1);
}

#include "../port/nfc/check_pn553.h"
#include "../port/haptic/check_haptic.h"
#include "../port/radio/linux/drivers/misc/mediatek/connectivity/common/pissarro_radio_memory.h"
#include "../port/radio/linux/drivers/misc/mediatek/connectivity/wlan/core/gen4m/mgmt/pissarro_ie.h"

static void check_radios(void)
{
	unsigned char vendor[] = { 0x00, 0x50, 0xf2, 1 };
	unsigned char ies[] = { 1, 0, 221, 4, 0, 0x50, 0xf2, 4, 221, 4, 0, 0x50, 0xf2, 1 };
	unsigned char overrun[] = { 1, 255, 221, 4, 0, 0x50, 0xf2, 1 };

	if (!radio_window_valid(RADIO_CONN, 0x50000000, 0x780000) ||
	    !radio_window_valid(RADIO_WIFI, 0x82000000, 0xf20000) ||
	    !radio_window_valid(RADIO_GPS, 0xbff00000, 0x100000) ||
	    radio_window_valid(RADIO_WIFI, 0x82100000, 0xf20000) ||
	    radio_window_valid(RADIO_GPS, 0xc0000000, 0x100000) ||
	    radio_window_valid(RADIO_CONN, 0x50000000, 0x100000) ||
	    radio_window_valid(RADIO_CONN, 0x8f900000, 0x780000) ||
	    !radio_conn_range(0x77ffff, 1) || radio_conn_range(0x77ffff, 2) ||
	    radio_conn_range(0x100, ~0U) || radio_conn_range(0x100, 0))
		fail("MT6877 radio memory owners and spans");
	for (unsigned int i = 0; i < 16; i++) {
		unsigned int shift = i % 8 * 3;
		unsigned int gps = (i == 0 || i == 2) ? 0 : 5;

		if (((radio_emi_permissions(RADIO_GPS, i / 8) >> shift) & 7) != gps ||
		    ((radio_emi_permissions(RADIO_CONN, i / 8) >> shift) & 7) != (i == 3 ? 0 : gps) ||
		    ((radio_emi_permissions(RADIO_WIFI, i / 8) >> shift) & 7) != 5)
			fail("MT6877 EMI MPU domains");
	}
	if (pissarro_ie(ies, sizeof(ies), 221, vendor) != ies + 8 ||
	    pissarro_ie(ies, sizeof(ies) - 1, 221, vendor) ||
	    pissarro_ie(overrun, sizeof(overrun), 221, vendor) ||
	    pissarro_ie(ies, 1, 1, NULL) || pissarro_ie(ies, sizeof(ies), 1, NULL) != ies)
		fail("gen4m variable-length IE bounds");
	if (!access("/sys/class/misc/conninfra_dev", F_OK) || !access("/sys/class/stpbt", F_OK))
		fail("MT6635 must not activate on QEMU virt");
	puts("MT6635 EMI, GNSS, Wi-Fi DMA windows, vendor IEs and board-only activation passed");
}

static void check_source(void)
{
	static const enum pissarro_source attached[] = {
		PISSARRO_UNCLASSIFIED, PISSARRO_DCP, PISSARRO_FLOAT, PISSARRO_SDP,
		PISSARRO_CDP, PISSARRO_DCP, PISSARRO_DCP, PISSARRO_DCP,
		PISSARRO_DCP, PISSARRO_DCP, PISSARRO_DCP, PISSARRO_DCP,
		PISSARRO_PD, PISSARRO_PD_DATA, PISSARRO_UNCLASSIFIED, PISSARRO_UNCLASSIFIED,
		PISSARRO_DCP, PISSARRO_UNCLASSIFIED,
	};
	unsigned char id[] = {0x58, 0x4d, 0x33, 0x35}, i350[] = {0x49, 0x33, 0x35, 0x30};
	unsigned char test_mode[] = {0, 0x9f, 0x07, 0x30};
	const char *model = pissarro_detector(id, 4), *alt = pissarro_detector(i350, 4);

	if (!model || strcmp(model, "XMUSB350") || !alt || strcmp(alt, "I350") ||
	    pissarro_detector(test_mode, 4) || pissarro_detector(id, 3) || pissarro_detector(id, -EIO))
		fail("Xiaomi USB detector ID and short reads");
	for (unsigned int i = 0; i < 256; i++) {
		unsigned char frame[] = {i, 0};
		enum pissarro_source source = pissarro_source_type(1, 1, frame, 2);
		enum pissarro_source expected = i < sizeof(attached) / sizeof(*attached) ?
			attached[i] : PISSARRO_UNCLASSIFIED;
		if (source != expected || pissarro_data_cable(source) != (i == 3 || i == 4 || i == 13) ||
		    pissarro_source_type(1, 0, frame, 2) != PISSARRO_NONE ||
		    pissarro_source_type(0, 1, frame, 2) != PISSARRO_UNCLASSIFIED ||
		    pissarro_source_type(1, -EIO, frame, 2) != PISSARRO_UNCLASSIFIED ||
		    pissarro_source_type(-EIO, 1, frame, 2) != PISSARRO_UNCLASSIFIED ||
		    pissarro_source_type(1, 1, frame, 1) != PISSARRO_UNCLASSIFIED ||
		    pissarro_source_type(1, 1, frame, -ENXIO) != PISSARRO_UNCLASSIFIED)
			fail("XMUSB350 type, read failure or unplug precedence");
		frame[1] = 1;
		if (pissarro_source_type(1, 1, frame, 2) != PISSARRO_UNCLASSIFIED)
			fail("XMUSB350 error status");
	}
	/* Check both polarities and every low-bit combination including ID,
	 * BVALID and UART; the analog switch must leave other controls alone.
	 */
	for (unsigned int old = 0; old < 0x10000; old++) {
		unsigned int reg = old | 0xa5a50000;
		unsigned int on = mt6877_dtm1_session(reg, 1);
		unsigned int off = mt6877_dtm1_session(on, 0);
		unsigned int soc = mt6877_acr6_route(reg, 1);
		if (on != ((reg & ~0x3434U) | 0x3424U) || off != ((reg & ~0x3434U) | 0x3410U) ||
		    mt6877_dtm1_session(reg, 0) != off || mt6877_dtm1_session(off, 1) != on ||
		    soc != (reg & ~0x800000U) || mt6877_acr6_route(soc, 0) != reg)
			fail("MT6877 USB2 DTM1 and BC11 switch transition");
	}
	puts("MT6360 VBUS, XMUSB350/I350 types, D+/D- routing and unplug precedence passed");
}

static void check_gauge(void)
{
	unsigned char name[PISSARRO_MAC_BYTES] = {
		0x4a, 0, 'B', 'Q', '2', '7', 'Z', '5', '6', '1', [34] = 0xc3, 12,
	};
	unsigned char cells[] = {0xa0, 0x0f, 0x04, 0x10};

	if (!pissarro_mac_valid(name, PISSARRO_DEVICE_NAME, 8) ||
	    pissarro_mac_valid(name, PISSARRO_DASTATUS1, 4) ||
	    pissarro_mac_valid(name, PISSARRO_DEVICE_NAME, 9) ||
	    pissarro_cells((char *)name + 2) != 1 || pissarro_cells("NFG1000A") != 1 ||
	    pissarro_cells("nfg1000b") != 1 || pissarro_cells("BQ28Z610") != 2 ||
	    pissarro_cells("BQ28Z620") || pissarro_pack_uv(cells) != 8200000)
		fail("fuel gauge model and cell data");
	name[3] ^= 1;
	if (pissarro_mac_valid(name, PISSARRO_DEVICE_NAME, 8))
		fail("fuel gauge checksum");
	name[35] = 0xff;
	cells[2] = cells[3] = 0xff;
	if (pissarro_mac_valid(name, PISSARRO_DEVICE_NAME, 8) || pissarro_pack_uv(cells))
		fail("fuel gauge frame length or missing cell");
	puts("Pissarro gauge model, checksum, frame size and dual-cell conversion passed");
}

static void check_power_temperatures(void)
{
	struct mt6359p_trim trim;
	int t;

	if (!pissarro_pack_deci_c(2675, &t) || t != -55 ||
	    !pissarro_pack_deci_c(2980, &t) || t != 250 ||
	    !pissarro_pack_deci_c(3329, &t) || t != 599 ||
	    !pissarro_pack_deci_c(3330, &t) || t != 600 ||
	    pissarro_pack_deci_c(0, &t) || pissarro_pack_deci_c(0xffff, &t))
		fail("Pissarro battery temperature / critical boundary");
	if (!sc8551_adc_ready(0x81, 0, 1) || sc8551_adc_ready(0x81, 0, 0) ||
	    sc8551_adc_ready(0x80, 1, 1) || sc8551_adc_ready(0, 0, 1) ||
	    !sc8551_die_deci_c(0x80, 11, &t) || t != -55 ||
	    !sc8551_die_deci_c(1, 2, &t) || t != 1290 || sc8551_die_deci_c(0xff, 0xff, &t))
		fail("SC8551A enable mask / signed die sample");
	if (!ln8000_adc_ready(0x20, 0x3e, 0, 1) || ln8000_adc_ready(0x20, 0x1e, 0, 1) ||
	    ln8000_adc_ready(0x40, 0x3e, 0, 1) || ln8000_adc_ready(0xc0, 0x3e, 2, 1) ||
	    !ln8000_die_deci_c(0x8b, 0xfd, &t) || t != 300 ||
	    !ln8000_die_deci_c(0xf8, 0x0e, &t) || t != -100 ||
	    !ln8000_die_deci_c(0xdc, 8, &t) || t != 1600 ||
	    ln8000_die_deci_c(0x84, 15, &t) || ln8000_die_deci_c(0, 0, &t))
		fail("LN8000 shutdown, adjacent ADC bits and die limits");
	if (!pissarro_charge_temp(100, 309, 289, &t) || t != 27000 ||
	    !pissarro_charge_temp(190, 1200, 1200, &t) || t != 119000 ||
	    !pissarro_charge_temp(191, 1200, 1200, &t) || t != 120000 ||
	    pissarro_charge_temp(0xffff, 250, 250, &t) || pissarro_charge_temp(0, 250, 250, &t))
		fail("MT6360 plus dual pump thermal trip");
	puts("MT6360 TEMP_JC, SC8551A and LN8000 charger samples passed");
	/* ELR8: no trim, valid trim, missing slope id, both slope signs,
	 * invalid golden reference and corrupt VTS. mV rounding is significant.
	 */
	if (!mt6359p_decode_trim(&trim, 0, 0, 0) ||
	    !mt6359p_die_temp(&trim, 1600, &t) || t != 25000 ||
	    mt6359p_die_temp(&trim, 0, &t) || mt6359p_die_temp(&trim, 4095, &t) ||
	    !mt6359p_decode_trim(&trim, 0x72fe, 0xe800, 1) ||
	    !mt6359p_die_temp(&trim, 2048, &t) || t != 25000 ||
	    !mt6359p_die_temp(&trim, 1536, &t) || t < 145700 || t > 145900 ||
	    !mt6359p_decode_trim(&trim, 0x720b, 2048, 0) ||
	    !mt6359p_die_temp(&trim, 2048, &t) || t < 11000 || t > 11200 ||
	    !mt6359p_decode_trim(&trim, 0x728b, 2048, 0) ||
	    !mt6359p_die_temp(&trim, 2048, &t) || t < 39700 || t > 40000 ||
	    !mt6359p_decode_trim(&trim, 0x4001, 1600, 1) ||
	    !mt6359p_die_temp(&trim, 1600, &t) || t != 26500 ||
	    mt6359p_decode_trim(&trim, 0x7201, 0, 1) ||
	    mt6359p_decode_trim(&trim, 0xffff, 0xffff, 0))
		fail("MT6359P thermal trim and ADC conversion");
	if (mt6359p_tsx_temp(32382) != 25500 || mt6359p_tsx_temp(16331) != 50000 ||
	    mt6359p_tsx_temp(5339) != 85000 || mt6359p_tsx_temp(3000) != 85000 ||
	    mt6359p_dcxo_temp(14000) != -11529 || mt6359p_dcxo_temp(25000) != -40000 ||
	    mt6359p_dcxo_temp(10000) != 117648 || mt6359p_dcxo_temp(9000) != 120000)
		fail("MT6359P oscillator temperature bounds");
	if (mt6635_temperature(0x66358a00, 54, 0, 0, 0) != 25 ||
	    mt6635_temperature(0x66358a10, 54, 0, 0, 0) != 28 ||
	    mt6635_temperature(0x66358a11, 36, 52, 11, 3) != -1 ||
	    mt6635_temperature(0x66358a11, 100, 54, 31, 0) != 120)
		fail("MT6635 RF die revisions and signed temperatures");
	puts("Battery shutdown boundary, MT6359P trim, oscillator and MT6635 RF samples passed");
}

static void check_lvts(void)
{
	int temp;

	if (mt6877_pack_rc(0x01abc123, 0x23def456, 0x45000000) != 0x012345 ||
	    mt6877_refine_rc(3000, 0) != 3000 || mt6877_refine_rc(3000, 3185) != 3185 ||
	    mt6877_refine_rc(3000, 3186) != 3000 || mt6877_refine_rc(3186, 3000) != 3186 ||
	    mt6877_sample_temp(0x10000, 50, &temp) || mt6877_sample_temp(0x4000, 50, &temp) ||
	    !mt6877_sample_temp(0x14000, 50, &temp) || temp != 25000 ||
	    !mt6877_sample_temp(0x12000, 50, &temp) || temp != 150230 ||
	    !mt6877_sample_temp(0x15000, 50, &temp) || temp != -37615)
		fail("MT6877 LVTS conversion");
	puts("MT6877 LVTS calibration math, sample validity and drift boundaries passed");
}

static void check_binder(const char *path)
{
	struct binder_version version = {};
	int fd = open(path, O_RDWR | O_CLOEXEC);

	if (fd < 0 || ioctl(fd, BINDER_VERSION, &version) < 0)
		fail(path);
	printf("%s protocol %d\n", path, version.protocol_version);
	if (version.protocol_version != BINDER_CURRENT_PROTOCOL_VERSION)
		fail("unexpected Binder ABI");
	struct flat_binder_object manager = { .hdr.type = BINDER_TYPE_BINDER };
	if (ioctl(fd, BINDER_SET_CONTEXT_MGR_EXT, &manager))
		fail("Binder context manager registration");
	close(fd);
}

static void check_mapper(void)
{
	static union {
		struct dm_ioctl io;
		char buf[16384];
	} list;
	struct dm_ioctl *io = &list.io;
	int fd = open("/dev/mapper/control", O_RDWR);
	unsigned int seen = 0;
	const char *required[] = { "verity", "default-key", "user", "crypt", "snapshot" };

	io->version[0] = DM_VERSION_MAJOR;
	io->data_size = sizeof(list);
	io->data_start = sizeof(*io);
	if (fd < 0 || ioctl(fd, DM_LIST_VERSIONS, io) < 0 || (io->flags & DM_BUFFER_FULL_FLAG))
		fail("DM_LIST_VERSIONS");
	for (unsigned int pos = io->data_start; pos < io->data_size;) {
		struct dm_target_versions *t = (void *)(list.buf + pos);

		for (size_t i = 0; i < sizeof(required) / sizeof(*required); i++) {
			if (!strcmp(required[i], t->name)) {
				printf("dm-%s %u.%u.%u\n", t->name, t->version[0], t->version[1], t->version[2]);
				seen |= 1U << i;
			}
		}
		if (!t->next)
			break;
		pos += t->next;
	}
	if (seen != (1U << (sizeof(required) / sizeof(*required))) - 1)
		fail("missing Android device-mapper target");
	close(fd);
}

static void check_pmic_calendar(void)
{
	static const struct {
		unsigned short raw[7];
		int year, month, day, hour, minute, second;
	} cases[] = {
		{ {0, 0, 0, 1, 0, 1, 2}, 1970, 1, 1, 0, 0, 0 },
		{ {59, 59, 23, 29, 0, 2, 56}, 2024, 2, 29, 23, 59, 59 },
		{ {59, 59, 23, 31, 0, 12, 57}, 2025, 12, 31, 23, 59, 59 },
		{ {0, 0, 0, 1, 0, 1, 58}, 2026, 1, 1, 0, 0, 0 },
		{ {59, 59, 23, 31, 0, 12, 127}, 2095, 12, 31, 23, 59, 59 },
	};
	const unsigned short spare[] = {0, 0, 0xa500, 0x5a00, 0xcd07, 0x6200, 0};
	unsigned short words[7];
	struct rtc_time tm = {0};

	for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
		memcpy(words, spare, sizeof(words));
		for (int j = 0; j < 7; ++j)
			words[j] |= cases[i].raw[j];
		pissarro_rtc_decode(&tm, words);
		if (tm.tm_year + 1900 != cases[i].year || tm.tm_mon + 1 != cases[i].month ||
		    tm.tm_mday != cases[i].day || tm.tm_hour != cases[i].hour ||
		    tm.tm_min != cases[i].minute || tm.tm_sec != cases[i].second)
			fail("MT6359P calendar decode");
		memcpy(words, spare, sizeof(words));
		if (pissarro_rtc_encode(words, &tm))
			fail("MT6359P calendar encode");
		for (int j = 0; j < 7; ++j)
			if (words[j] != (spare[j] | cases[i].raw[j]))
				fail("MT6359P alarm or spare byte");
	}
	memcpy(words, spare, sizeof(words));
	tm.tm_year = 196;
	if (pissarro_rtc_encode(words, &tm) != -ERANGE)
		fail("MT6359P upper year wrap");
	tm.tm_year = 69;
	if (pissarro_rtc_encode(words, &tm) != -ERANGE || memcmp(words, spare, sizeof(words)))
		fail("MT6359P pre-epoch write");
	puts("MT6359P 1968-based calendar, leap day, rollover and alarm spare fields passed");
}

static void check_restart_modes(void)
{
	/* PDN1 also holds Android, GPIO clock, power-on timer and debug bits.
	 * NONRST2 contains boot-stage fields and is not the PMIC register.
	 */
	static const struct {
		const char *cmd;
		unsigned int pdn1_clear, pdn1_set, automatic;
	} cases[] = {
		{ NULL, 0, 0, 1 }, { "", 0, 0, 1 }, { "normal", 0, 0, 1 },
		{ "bootloader", 0x6030, 0x2000, 0 }, { "kpoc", 0x6030, 0x4000, 0 },
		{ "recovery", 0x60b0, 0x0010, 0 }, { "charger", 0, 0, 0 },
		{ "bootloader2", 0, 0, 1 }, { "recovery,quiescent", 0, 0, 1 },
		{ "Recovery", 0, 0, 1 }, { "fastboot", 0, 0, 1 },
		{ "charger\n", 0, 0, 1 }, { "dm-verity device corrupted", 0, 0, 1 },
	};

	for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
		const char *cmd = cases[i].cmd;
		struct pissarro_restart reason = pissarro_restart_reason(cmd);

		if (reason.pdn1_mask != cases[i].pdn1_clear || reason.pdn1_value != cases[i].pdn1_set)
			fail("MT6359P LK restart marker or alarm mask");
		for (unsigned int bit = 0; bit < 32; bit++) {
			unsigned int before = (1U << bit) ^ 0xdac52001U;
			unsigned int expected = cases[i].automatic ? before | 0x2000 : before & ~0x2000U;

			if (pissarro_nonrst2(before, cmd) != expected)
				fail("MT6877 TOPRGU restart or boot stage");
		}
	}
	puts("MT6359P LK restart markers, recovery alarm mask and TOPRGU boot stages passed");
}

/* Exercise the Android RTC ABI with the virt machine's PL031, never a phone. */
static void check_rtc(void)
{
	struct rtc_time now;
	struct rtc_wkalrm alarm = { .enabled = 1 }, readback;
	struct tm utc;
	int fd;

	if (device_node("/sys/class/rtc/rtc0/dev", "/dev/rtc0", S_IFCHR))
		fail("rtc0 device");
	fd = open("/dev/rtc0", O_RDWR | O_CLOEXEC);
	if (fd < 0 || ioctl(fd, RTC_RD_TIME, &now))
		fail("RTC_RD_TIME");
	struct tm clock = {
		.tm_year = now.tm_year, .tm_mon = now.tm_mon, .tm_mday = now.tm_mday,
		.tm_hour = now.tm_hour, .tm_min = now.tm_min, .tm_sec = now.tm_sec,
	};
	time_t stamp = timegm(&clock);
	if (stamp < 0 || llabs((long long)stamp - time(NULL)) > 5)
		fail("RTC to system time handoff");
	stamp += 60;
	if (!gmtime_r(&stamp, &utc))
		fail("RTC alarm time");
	alarm.time = (struct rtc_time) {
		.tm_year = utc.tm_year, .tm_mon = utc.tm_mon, .tm_mday = utc.tm_mday,
		.tm_hour = utc.tm_hour, .tm_min = utc.tm_min, .tm_sec = utc.tm_sec,
	};
	if (ioctl(fd, RTC_WKALM_SET, &alarm) || ioctl(fd, RTC_WKALM_RD, &readback) ||
	    !readback.enabled || readback.time.tm_year != utc.tm_year || readback.time.tm_mon != utc.tm_mon ||
	    readback.time.tm_mday != utc.tm_mday || readback.time.tm_hour != utc.tm_hour ||
	    readback.time.tm_min != utc.tm_min || readback.time.tm_sec != utc.tm_sec ||
	    ioctl(fd, RTC_AIE_OFF, 0) || ioctl(fd, RTC_WKALM_RD, &readback) || readback.enabled)
		fail("RTC wake alarm round trip");
	close(fd);
	puts("PL031 RTC to wall clock, alarm readback and disarm passed");
}

static void check_goodix(void)
{
	/* Two-finger capture from the Ac1d1x Pissarro bring-up log. */
	unsigned char frame[] = {
		0x80, 0xad, 0x02, 0, 0, 0, 0x01, 0x2f,
		0x02, 0x01, 0x0f, 0x5e, 0x29, 0xfb, 0x0c, 0xa3,
		0x12, 0x00, 0x16, 0x72, 0x27, 0xf6, 0x0c, 0xac, 0x04, 0xb2,
	};
	unsigned char wake[] = { 0x20, 0, 0, 0, 0xcc, 0, 0, 0xec };
	const unsigned char presets[3][4] = { {3, 3, 1, 3}, {2, 4, 2, 3}, {4, 4, 3, 1} };
	struct gt9896_settings s = gt9896_defaults;
	unsigned char cmd[5];
	int info[] = { 0, 6, 0, 0 };

	if (!gt9896_checksum_valid(frame, 6) || !gt9896_checksum_valid(frame + 8, 16) ||
	    gt9896_double_tap(frame) || !gt9896_double_tap(wake))
		fail("Yellowstone contact and gesture recognition");
	frame[10] ^= 1;
	wake[7] ^= 1;
	if (gt9896_checksum_valid(frame + 8, 16) || gt9896_double_tap(wake))
		fail("Yellowstone damaged event accepted");
	if (gt9896_mode_request(&s, presets, 5, info) || memcmp(info, (int[]){1, 1, 1, 3}, sizeof(info)) ||
	    gt9896_mode_request(&s, presets, 0, (int[4]){0, 0, 1}) ||
	    gt9896_mode_request(&s, presets, 0, (int[4]){0, 8, 3}) ||
	    gt9896_mode_request(&s, presets, 0, (int[4]){0, 14, 1}) ||
	    gt9896_mode_request(&s, presets, 0, (int[4]){0, 6, 2}))
		fail("Xiaomi touch presets");
	gt9896_game_command(&s, cmd);
	if (memcmp(cmd, (unsigned char[]){0x0e, 0xa2, 0x93, 0x01, 0x43}, sizeof(cmd)))
		fail("Yellowstone rotation, profile and checksum");
	if (gt9896_mode_request(&s, presets, 0, (int[4]){0, 6, 99}) ||
	    gt9896_mode_request(&s, presets, 0, (int[4]){0, 7, -1}) ||
	    gt9896_mode_request(&s, presets, 0, (int[4]){0, -1, 3}) != -EOPNOTSUPP ||
	    gt9896_mode_request(&s, presets, 0, (int[4]){1, 6, 1}) != -EINVAL ||
	    gt9896_mode_request(&s, presets, 7, (int[4]){0, 0, 1}) != -ENOTTY)
		fail("Xiaomi touch bounds");
	gt9896_game_command(&s, cmd);
	if (memcmp(cmd, (unsigned char[]){0x0e, 0xa4, 0x19, 0, 0xcb}, sizeof(cmd)))
		fail("Yellowstone out-of-range profile selection");
	if (gt9896_mode_request(&s, presets, 6, (int[4]){0, 0}) || !s.double_tap)
		fail("Xiaomi game reset changed double tap");
	gt9896_game_command(&s, cmd);
	if (memcmp(cmd, (unsigned char[]){0x0f, 0x80, 0x80, 0x01, 0x0f}, sizeof(cmd)))
		fail("Yellowstone orientation lost on game reset");
	puts("GT9896: contact capture, double-tap checksum, rotation and Xiaomi game modes passed");
}

static void check_k16(void)
{
	const char *names[] = { "k16_38_0e_0b_dsc_vdo", "k16_38_0c_0a_dsc_vdo" };
	const char preset[] = "td4330_fhdp_dsi_cmd_auo_rt4831_drv";
	unsigned char tag[64] = { [8] = 1 };

	for (int id = 0; id < 2; ++id) {
		int size = 20 + strlen(names[id]) + 1;

		if (k16_lk_split_matches(preset, sizeof(preset), id, 1, 1) ||
		    k16_lk_split_matches(preset, sizeof(preset), id, 0, 0) ||
		    !k16_lk_split_matches(preset, sizeof(preset), id, 0, 1) ||
		    k16_lk_split_matches(preset, sizeof(preset) - 1, id, 0, 1) ||
		    k16_lk_split_matches(names[id], size - 20, !id, 0, 1) ||
		    !k16_lk_split_matches(names[id], size - 20, id, 1, 0))
			fail("DTBO preset vs actual LK display");
		memcpy(tag + 20, names[id], size - 20);
		if (!k16_lk_tag_matches(tag, size, id) || k16_lk_tag_matches(tag, size, !id) ||
		    k16_lk_tag_matches(tag, size - 1, id) || k16_lk_tag_matches(tag, 8, id) ||
		    k16_lk_tag_matches(NULL, 0, id))
			fail("LK K16 identity or tag bounds");
		tag[8] = 0;
		if (k16_lk_tag_matches(tag, size, id))
			fail("unconnected K16 selected");
		tag[8] = 1;
		tag[size - 1] = 'x';
		if (k16_lk_tag_matches(tag, sizeof(tag), id))
			fail("unexpected K16 suffix");
	}
	if (!k16_lk_name_matches("dsi_k16_38_0c_0a_dsc_vdo", sizeof("dsi_k16_38_0c_0a_dsc_vdo"), 1) ||
	    !k16_lk_name_matches("k16_38_0e_0b_dsc_vdo_lcm_drv", sizeof("k16_38_0e_0b_dsc_vdo_lcm_drv"), 0))
		fail("LK K16 alternate names");
	puts("K16: both LK identities, mismatches, absent display and truncated tags passed");
}

static void check_bootinfo(void)
{
	const char *mode = "/sys/class/BOOT/BOOT/boot/boot_mode";
	const char *type = "/sys/class/BOOT/BOOT/boot/boot_type";
	struct stat tag;
	char report[1024];
	int fd;
	ssize_t len;

	if (stat("/sys/firmware/devicetree/base/chosen/atag,boot", &tag))
		fail("LK boot tag");
	if (tag.st_size == 16) {
		const char *files[] = {mode, type, "/proc/boot_mode"};
		const char *expect[] = {"7\n", "2\n", "\n\rMTK BOOT MODE : ALARM BOOT\n"};

		for (size_t i = 0; i < sizeof(files) / sizeof(*files); ++i) {
			fd = open(files[i], O_RDONLY);
			if (fd < 0 || read(fd, report, sizeof(report)) != (ssize_t)strlen(expect[i]) ||
			    memcmp(report, expect[i], strlen(expect[i])))
				fail(files[i]);
			close(fd);
		}
	} else if (tag.st_size != 8 || !access(mode, F_OK) || !access(type, F_OK) ||
		   !access("/proc/boot_mode", F_OK)) {
		fail("truncated LK tag exposed boot mode");
	}
	fd = open("/proc/bootprof", O_RDWR);
	if (fd < 0 || write(fd, "begin", 5) != 5 || write(fd, "0", 1) != 1 ||
	    write(fd, "muted", 5) != 5 || write(fd, "1", 1) != 1 ||
	    write(fd, "finish", 6) != 6 || write(fd, "0", 1) != 1 || lseek(fd, 0, SEEK_SET) != 0)
		fail("bootprof marker write");
	len = read(fd, report, sizeof(report) - 1);
	if (len <= 0)
		fail("bootprof read");
	report[len] = 0;
	if (!strstr(report, "0\t    BOOT PROF") || !strstr(report, ": begin\n") ||
	    strstr(report, "muted") || !strstr(report, ": finish\n"))
		fail("bootprof marker gating");
	close(fd);
	printf("LK tag (%ld bytes) and bootprof pause/resume passed\n", (long)tag.st_size);
}

static void check_zram(void)
{
	FILE *attr = fopen("/sys/block/zram0/max_comp_streams", "r");
	long streams;

	if (!attr || fscanf(attr, "%ld", &streams) != 1 || streams != sysconf(_SC_NPROCESSORS_ONLN))
		fail("ZRAM per-CPU streams");
	fclose(attr);
	printf("ZRAM compression streams: %ld online CPUs\n", streams);
}

static void check_cgroups(void)
{
	static const struct {
		const char *path;
		const char *controller;
	} groups[] = {
		{ "/dev/blkio", "blkio" }, { "/dev/cpuctl", "cpu" },
		{ "/dev/memcg", "memory" }, { "/dev/stune", "schedtune" },
	};

	for (size_t i = 0; i < sizeof(groups) / sizeof(*groups); i++) {
		if (mkdir(groups[i].path, 0755) ||
		    mount("none", groups[i].path, "cgroup", 0, groups[i].controller))
			fail(groups[i].path);
	}
	/* Android 13 mounts cpuset without the controller prefix. */
	if (mkdir("/dev/cpuset", 0755) || mount("none", "/dev/cpuset", "cpuset", 0, NULL) ||
	    access("/dev/cpuset/cpus", F_OK) || mkdir("/dev/cpuctl/top-app", 0755) ||
	    access("/dev/cpuctl/top-app/cpu.uclamp.min", F_OK))
		fail("Android task profiles");
	puts("Android cgroup controllers mounted");
}

static void check_program(const char *program)
{
	int status;
	pid_t pid = fork();

	if (!pid) {
		execl(program, program, (char *)NULL);
		perror(program);
		_exit(127);
	}
	if (pid < 0 || waitpid(pid, &status, 0) != pid)
		fail(program);
	if (!WIFEXITED(status) || WEXITSTATUS(status)) {
		fprintf(stderr, "%s: wait status %#x\n", program, status);
		reboot(RB_POWER_OFF);
		_exit(1);
	}
}

static void load_module(const char *path, const char *params)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0 || syscall(SYS_finit_module, fd, params, 0))
		fail(path);
	close(fd);
}

static void check_mtkaif(void)
{
	struct mtkaif_phase_scan good = { 0 }, stuck = { 0 };

	if (mtkaif_sample(&good, 0, 0x30000321) != -EINVAL)
		fail("MTKAIF incomplete read");
	for (unsigned int phase = 0; phase <= MTKAIF_MAX_PHASE; phase++) {
		unsigned int mon = MTKAIF_DONE | 0x321;

		if (phase >= 1 && phase <= 10)
			mon += 1;
		if (phase >= 15)
			mon -= 0x10;
		if (phase == MTKAIF_MAX_PHASE)
			mon += 0x100;
		if (mtkaif_sample(&good, phase, mon) != (phase == MTKAIF_MAX_PHASE) ||
		    mtkaif_sample(&stuck, phase, MTKAIF_DONE | 0x321) !=
				(phase == MTKAIF_MAX_PHASE ? -ERANGE : 0))
			fail("MTKAIF phase transitions");
	}
	if (good.phase[0] != 0 || good.phase[1] != 14 || good.phase[2] != 41 ||
	    good.cycle[0] != 1 || good.cycle[1] != 2 || good.cycle[2] != 3 ||
	    mtkaif_sample(&good, 43, MTKAIF_DONE) != -EINVAL)
		fail("MTKAIF alignment");
	puts("MTKAIF three-lane phase selection and timeout checks passed");
}

static void check_display(void)
{
	load_module("/drm_shmem_helper.ko", "");
	load_module("/vkms.ko", "enable_cursor=1 enable_writeback=1 enable_overlay=1");
	if (mkdir("/dev/dri", 0755) || device_node("/sys/class/drm/card0/dev", "/dev/dri/card0", S_IFCHR))
		fail("VKMS primary node");
	check_program("/hwc64");
	check_program("/hwc32");
}

static void check_usb(void)
{
	load_module("/dummy_hcd.ko", "tick_us=1000");
	if (mkdir("/config/usb_gadget/g1", 0770) ||
	    mkdir("/config/usb_gadget/g1/functions/ffs.adb", 0770) ||
	    mount("adb", "/adb", "functionfs", 0, "uid=2000,gid=2000") ||
	    access("/adb/ep0", F_OK))
		fail("ADB FunctionFS");
	puts("ADB FunctionFS control endpoint ready");
	check_program("/mtp64");
	check_program("/mtp32");
	check_program("/accessory64");
	check_program("/accessory32");
	if (umount("/adb") || rmdir("/config/usb_gadget/g1/functions/ffs.adb") ||
	    rmdir("/config/usb_gadget/g1") || !access("/sys/class/android_usb/android0/state", F_OK))
		fail("USB gadget removal");
}

int main(void)
{
	struct utsname uts;

	setbuf(stdout, NULL);
	if (uname(&uts) < 0 || strncmp(uts.release, "7.4", 3) || sysconf(_SC_PAGESIZE) != 4096)
		fail("kernel identification");
	printf("%s %s; 4 KiB pages\n", uts.release, uts.machine);
	if (mount("tmpfs", "/dev", "tmpfs", MS_NOSUID, "mode=0755") ||
	    mount("sysfs", "/sys", "sysfs", 0, NULL) ||
	    mount("proc", "/proc", "proc", 0, NULL) ||
	    mkdir("/dev/mapper", 0755) ||
	    device_node("/sys/class/misc/device-mapper/dev", "/dev/mapper/control", S_IFCHR) ||
	    device_node("/sys/class/misc/ion/dev", "/dev/ion", S_IFCHR) ||
	    device_node("/sys/class/misc/ashmem/dev", "/dev/ashmem", S_IFCHR) ||
	    mkdir("/dev/binderfs", 0755) ||
	    mount("binder", "/dev/binderfs", "binder", 0, "stats=global") < 0 ||
	    mount("selinuxfs", "/selinux", "selinuxfs", 0, NULL) < 0 ||
	    mount("configfs", "/config", "configfs", 0, NULL) < 0)
		fail("Android filesystems");
	if (getenv("CI_REOPEN")) {
		check_program("/storage");
		if (umount("/data"))
			fail("cold boot unmount");
		puts("PASS: independent UFS cold boot");
		tcdrain(STDOUT_FILENO);
		reboot(RB_POWER_OFF);
		return 1;
	}
	check_binder("/dev/binderfs/binder");
	check_binder("/dev/binderfs/hwbinder");
	check_binder("/dev/binderfs/vndbinder");
	check_mapper();
	check_bootinfo();
	check_k16();
	load_module("/lk_scanout.ko", "");
	check_goodix();
	check_pn553();
	check_radios();
	check_haptic();
	check_program("/irtx64");
	check_program("/irtx32");
	check_program("/mali64");
	check_program("/mali32");
	check_mtkaif();
	check_display();
	load_module("/snd-aloop.ko", "index=0 pcm_substreams=1");
	check_program("/pcm64");
	check_program("/pcm32");
	check_program("/utos64");
	check_program("/utos32");
	check_pmic_calendar();
	check_restart_modes();
	check_rtc();
	check_zram();
	check_lvts();
	check_program("/cpufreq");
	check_power_temperatures();
	check_gauge();
	check_source();
	check_program("/memory64");
	check_program("/memory32");
	check_program("/storage");
	check_program("/incfs64");
	check_program("/incfs32");
	if (umount("/data"))
		fail("encrypted IncFS backing volume");
	check_program("/network");
	check_usb();
	check_cgroups();
	check_program("/schedtune");
	load_module("/cpufreq-dt.ko", "");
	load_module("/sched_energy.ko", "");
	check_program("/freqtimes");
	check_program("/uidstats");
	check_program("/blkio");
	if (access("/selinux/enforce", F_OK))
		fail("SELinux interface");
	puts("PASS: Pissarro kernel VM smoke");
	tcdrain(STDOUT_FILENO);
	reboot(RB_POWER_OFF);
	return 1;
}
