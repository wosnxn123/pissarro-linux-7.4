// SPDX-License-Identifier: GPL-2.0-only
/* QEMU only: exercise the native and compat ALSA UAPI through snd-aloop. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <sound/asound.h>

#include "device_node.h"

#define CHECK(expr) do { if (!(expr)) { \
	fprintf(stderr, "%zu-bit ALSA %s:%d: %s (%m)\n", sizeof(void *) * 8, __FILE__, __LINE__, #expr); \
	exit(1); \
} } while (0)

#define OPEN_NODE(name, flags) open_node("/sys/class/sound/" name "/dev", "/dev/snd/" name, flags)

enum {
	RATE = 48000,
	PERIOD = RATE / 50,
	BUFFER = RATE * 2,
	PATTERN = PERIOD * 5,
};

typedef uint16_t frame[2];
static frame playback[BUFFER];

static int open_node(const char *attr, const char *path, int flags)
{
	CHECK(device_node(attr, path, S_IFCHR) == 0);
	int fd = open(path, flags);
	CHECK(unlink(path) == 0);
	CHECK(fd >= 0);
	return fd;
}

/* Like a tinyalsa mixer, resolve the control by name, not a fixed numid.
 * Playback D0 drives the slave controls on capture D1, substream 0.
 */
static unsigned int find_active(int ctl)
{
	struct snd_ctl_card_info card = { 0 };
	struct snd_ctl_elem_list list = { 0 };
	struct snd_ctl_elem_id ids[16];
	struct snd_ctl_elem_info info = { 0 };

	CHECK(ioctl(ctl, SNDRV_CTL_IOCTL_CARD_INFO, &card) == 0);
	CHECK(card.card == 0 && !strcmp((char *)card.driver, "Loopback"));
	CHECK(ioctl(ctl, SNDRV_CTL_IOCTL_ELEM_LIST, &list) == 0 && list.count);
	list.pids = ids;
	list.space = sizeof(ids) / sizeof(ids[0]);
	while (list.offset < list.count && !info.id.numid) {
		CHECK(ioctl(ctl, SNDRV_CTL_IOCTL_ELEM_LIST, &list) == 0);
		CHECK(list.used && list.used <= list.space);
		for (unsigned int i = 0; i < list.used; i++) {
			if (ids[i].iface == SNDRV_CTL_ELEM_IFACE_PCM &&
			    ids[i].device == 1 && ids[i].subdevice == 0 &&
			    !strcmp((char *)ids[i].name, "PCM Slave Active")) {
				info.id.numid = ids[i].numid;
				break;
			}
		}
		list.offset += list.used;
	}
	CHECK(info.id.numid && ioctl(ctl, SNDRV_CTL_IOCTL_ELEM_INFO, &info) == 0);
	CHECK(info.type == SNDRV_CTL_ELEM_TYPE_BOOLEAN && info.count == 1);
	CHECK(info.access & SNDRV_CTL_ELEM_ACCESS_READ);
	return info.id.numid;
}

static long active(int ctl, unsigned int numid)
{
	struct snd_ctl_elem_value value = { .id.numid = numid };

	CHECK(ioctl(ctl, SNDRV_CTL_IOCTL_ELEM_READ, &value) == 0);
	return value.value.integer.value[0];
}

static void prepare(int fd, int stream, unsigned int device)
{
	struct snd_pcm_info info = { 0 };
	struct snd_pcm_hw_params hw = { .rmask = UINT_MAX };
	struct snd_pcm_sw_params sw = {
		.period_step = 1,
		.avail_min = PERIOD,
		.start_threshold = BUFFER + 1, /* explicit START after priming */
		.stop_threshold = BUFFER,
	};
	static const struct {
		int param;
		unsigned int value;
	} exact[] = {
		{ SNDRV_PCM_HW_PARAM_CHANNELS, 2 },
		{ SNDRV_PCM_HW_PARAM_RATE, RATE },
		{ SNDRV_PCM_HW_PARAM_PERIOD_SIZE, PERIOD },
		{ SNDRV_PCM_HW_PARAM_BUFFER_SIZE, BUFFER },
	};

	CHECK(ioctl(fd, SNDRV_PCM_IOCTL_INFO, &info) == 0);
	CHECK(info.card == 0 && info.device == device && info.subdevice == 0 && info.stream == stream);
	hw.masks[SNDRV_PCM_HW_PARAM_ACCESS].bits[0] = 1U << SNDRV_PCM_ACCESS_RW_INTERLEAVED;
	hw.masks[SNDRV_PCM_HW_PARAM_FORMAT].bits[0] = 1U << SNDRV_PCM_FORMAT_S16_LE;
	hw.masks[SNDRV_PCM_HW_PARAM_SUBFORMAT].bits[0] = 1U << SNDRV_PCM_SUBFORMAT_STD;
	for (size_t i = 0; i < sizeof(hw.intervals) / sizeof(hw.intervals[0]); i++)
		hw.intervals[i].max = UINT_MAX;
	for (size_t i = 0; i < sizeof(exact) / sizeof(exact[0]); i++) {
		struct snd_interval *p = &hw.intervals[exact[i].param - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];

		p->min = p->max = exact[i].value;
		p->integer = 1;
	}
	CHECK(ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &hw) == 0);
	for (size_t i = 0; i < sizeof(exact) / sizeof(exact[0]); i++) {
		const struct snd_interval *p = &hw.intervals[exact[i].param - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];

		CHECK(p->min == exact[i].value && p->max == exact[i].value);
	}
	CHECK(hw.intervals[SNDRV_PCM_HW_PARAM_FRAME_BITS - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL].min == 32);
	CHECK(ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw) == 0 && sw.boundary > BUFFER);
	CHECK(ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) == 0);
}

static void verify_capture(int capture)
{
	frame input[PERIOD];
	size_t matched = 0;

	/* Capture starts first. Only complete silent frames may precede the
	 * pattern; once it starts, compare every byte across read boundaries.
	 */
	while (matched < PATTERN) {
		struct snd_xferi xfer = { .buf = input, .frames = PERIOD };

		CHECK(ioctl(capture, SNDRV_PCM_IOCTL_READI_FRAMES, &xfer) == 0);
		CHECK(xfer.result > 0 && xfer.result <= PERIOD);
		for (long i = 0; i < xfer.result && matched < PATTERN; i++) {
			if (!matched && !input[i][0] && !input[i][1])
				continue;
			CHECK(!memcmp(input[i], playback[matched], sizeof(frame)));
			matched++;
		}
	}
}

int main(void)
{
	CHECK(mkdir("/dev/snd", 0755) == 0);
	int ctl = OPEN_NODE("controlC0", O_RDWR);
	int play = OPEN_NODE("pcmC0D0p", O_WRONLY);
	int capture = OPEN_NODE("pcmC0D1c", O_RDONLY);
	CHECK(rmdir("/dev/snd") == 0);

	alarm(10);
	unsigned int numid = find_active(ctl);
	prepare(play, SNDRV_PCM_STREAM_PLAYBACK, 0);
	prepare(capture, SNDRV_PCM_STREAM_CAPTURE, 1);

	/* Distinct channel tags and a long zero tail keep the playback ring
	 * supplied even if the guest is descheduled between capture reads.
	 */
	for (unsigned int i = 0; i < PATTERN; i++) {
		playback[i][0] = i + 1;
		playback[i][1] = 0xa5a5 ^ (i * 257);
	}
	struct snd_xferi xfer = { .buf = playback, .frames = BUFFER };
	CHECK(ioctl(play, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &xfer) == 0 && xfer.result == BUFFER);
	CHECK(active(ctl, numid) == 0);
	CHECK(ioctl(capture, SNDRV_PCM_IOCTL_START) == 0);
	CHECK(ioctl(play, SNDRV_PCM_IOCTL_START) == 0);
	CHECK(active(ctl, numid) == 1);
	verify_capture(capture);
	CHECK(ioctl(play, SNDRV_PCM_IOCTL_DROP) == 0);
	CHECK(active(ctl, numid) == 0);
	CHECK(ioctl(capture, SNDRV_PCM_IOCTL_DROP) == 0);
	CHECK(close(capture) == 0 && close(play) == 0 && close(ctl) == 0);
	printf("%zu-bit ALSA snd-aloop: controls and %d stereo S16_LE frames at %d Hz passed\n",
	       sizeof(void *) * 8, PATTERN, RATE);
	return 0;
}
