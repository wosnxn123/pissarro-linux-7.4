/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CI_PCM_PARAMS_H
#define CI_PCM_PARAMS_H

#include <limits.h>
#include <sound/asound.h>
#include <sys/ioctl.h>

/* Native and compat UAPIs. Prime before START, so the first frame is known. */
static void prepare_pcm(int fd, int stream, int card, unsigned int device,
			unsigned int rate, unsigned int period, unsigned int buffer)
{
	struct snd_pcm_info info = { 0 };
	struct snd_pcm_hw_params hw = { .rmask = UINT_MAX };
	struct snd_pcm_sw_params sw = {
		.period_step = 1, .avail_min = period,
		.start_threshold = buffer + 1, .stop_threshold = buffer,
	};
	const struct {
		int param;
		unsigned int value;
	} exact[] = {
		{ SNDRV_PCM_HW_PARAM_CHANNELS, 2 },
		{ SNDRV_PCM_HW_PARAM_RATE, rate },
		{ SNDRV_PCM_HW_PARAM_PERIOD_SIZE, period },
		{ SNDRV_PCM_HW_PARAM_BUFFER_SIZE, buffer },
	};

	CHECK(ioctl(fd, SNDRV_PCM_IOCTL_INFO, &info) == 0);
	CHECK(info.card == card && info.device == device && !info.subdevice && info.stream == stream);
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
	CHECK(ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw) == 0 && sw.boundary > buffer);
	CHECK(ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) == 0);
}
#endif
