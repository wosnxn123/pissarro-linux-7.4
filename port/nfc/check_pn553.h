/* SPDX-License-Identifier: GPL-2.0-only */
/* Include after fail() in the CI initramfs. Never opens a device node. */
#include "linux/drivers/nfc/pn553.h"

static void check_pn553(void)
{
	static const struct {
		unsigned int mode;
		const char *trace;
	} cases[] = {
		{ 0, "fv" }, { 1, "fV" }, { 2, "V.F.v.V." },
		{ 4, "F." }, { 5, ".v.V." }, { 6, "f" },
	};
	const struct pn553_sequence *seq;
	const unsigned int set_power = _IOW(0xe9, 1, unsigned int);

	for (unsigned int i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		const char *trace = cases[i].trace;

		if (pn553_decode_ioctl(set_power, cases[i].mode, &seq) || seq->count > 4)
			fail("PN553 power request");
		for (unsigned int j = 0; j < seq->count; j++) {
			struct pn553_step step = seq->steps[j];
			char pin;

			switch (step.action) {
			case PN553_VEN_HIGH: pin = 'V'; break;
			case PN553_VEN_LOW: pin = 'v'; break;
			case PN553_FIRM_HIGH: pin = 'F'; break;
			case PN553_FIRM_LOW: pin = 'f'; break;
			case PN553_WAIT: pin = 0; break;
			default: fail("PN553 unknown pin"); return;
			}
			if (pin && *trace++ != pin)
				fail("PN553 pin order or polarity");
			if (step.delay_ms && (step.delay_ms != 10 || *trace++ != '.'))
				fail("PN553 guard time");
		}
		if (*trace)
			fail("PN553 incomplete transition");
	}
	if (pn553_decode_ioctl(set_power, 3, &seq) != -EOPNOTSUPP ||
	    pn553_decode_ioctl(set_power, 7, &seq) != -EINVAL ||
	    pn553_decode_ioctl(set_power, ~0UL, &seq) != -EINVAL ||
	    pn553_decode_ioctl(_IOR(0xe9, 1, unsigned int), 1, &seq) != -ENOTTY ||
	    pn553_decode_ioctl(_IOW(0xe9, 2, unsigned int), 1, &seq) != -ENOTTY ||
	    pn553_decode_ioctl(_IOR(0xe9, 3, unsigned int), 0, &seq) != -ENOTTY)
		fail("PN553 accepted invalid power request or eSE command");
	puts("PN553: Android power/reset timing and unsupported eSE requests passed");
}
