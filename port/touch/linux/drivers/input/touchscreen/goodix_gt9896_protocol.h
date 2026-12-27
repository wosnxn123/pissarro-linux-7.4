/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GOODIX_GT9896_PROTOCOL_H
#define GOODIX_GT9896_PROTOCOL_H

/* Yellowstone header and contact array have independent big-endian sums. */
static inline int gt9896_checksum_valid(const unsigned char *data, unsigned int size)
{
	unsigned int sum = 0, i;

	for (i = 0; i < size; i++)
		sum += data[i];
	return sum == (data[size] << 8 | (unsigned int)data[size + 1]);
}

static inline int gt9896_double_tap(const unsigned char *header)
{
	return (header[0] & 0x20) && header[4] == 0xcc && gt9896_checksum_valid(header, 6);
}

/* Xiaomi TouchFeature mode and ioctl numbers from Rely xiaomi_touch.h. */
enum gt9896_mode {
	GT_GAME, GT_ACTIVE, GT_TAP, GT_FOLLOW, GT_AIM, GT_STABILITY,
	GT_EXPERT, GT_EDGE, GT_ORIENTATION, GT_GAME_MODES,
	GT_DOUBLE_TAP = 14,
};

enum gt9896_op {
	GT_SET, GT_GET, GT_DEFAULT, GT_MIN, GT_MAX, GT_GET_ALL, GT_RESET,
};

struct gt9896_settings {
	unsigned char mode[GT_GAME_MODES];
	unsigned char double_tap;
};

static const struct gt9896_settings gt9896_defaults = {
	.mode = { [GT_EXPERT] = 1, [GT_EDGE] = 2 },
};

/* The vendor ABI reuses the beginning of the request for the reply. Only
 * screen 0 exists. Do not accept raw data capture or arbitrary commands.
 */
static inline int gt9896_mode_request(struct gt9896_settings *settings,
				      const unsigned char presets[3][4],
				      unsigned int op, int msg[4])
{
	static const unsigned char maximum[GT_GAME_MODES] = { 1, 1, 4, 4, 4, 4, 3, 3, 3 };
	unsigned int mode = msg[1];
	unsigned char *value;
	int v, initial, low, high;

	if (msg[0] != 0)
		return -EINVAL;
	if (mode == GT_DOUBLE_TAP) {
		value = &settings->double_tap;
		initial = low = 0;
		high = 1;
	} else if (mode < GT_GAME_MODES) {
		value = &settings->mode[mode];
		initial = gt9896_defaults.mode[mode];
		low = mode == GT_EXPERT;
		high = maximum[mode];
	} else {
		return -EOPNOTSUPP;
	}

	switch (op) {
	case GT_GET:
	case GT_DEFAULT:
	case GT_MIN:
	case GT_MAX:
	case GT_GET_ALL:
		msg[0] = *value;
		msg[1] = initial;
		msg[2] = low;
		msg[3] = high;
		if (op != GT_GET_ALL)
			msg[0] = msg[op - GT_GET];
		return 0;
	case GT_SET:
		v = msg[2];
		*value = v < low ? low : v > high ? high : v;
		if (mode == GT_EXPERT)
			memcpy(&settings->mode[GT_TAP], presets[*value - 1], 4);
		break;
	case GT_RESET:
		/* Resetting the game group preserves rotation and wake gestures. */
		if (mode == GT_GAME)
			memcpy(settings->mode, gt9896_defaults.mode, GT_ORIENTATION);
		else
			*value = initial;
		break;
	default:
		return -ENOTTY;
	}
	msg[0] = 0;
	return 0;
}

static inline void gt9896_game_command(const struct gt9896_settings *settings,
				       unsigned char cmd[5])
{
	const unsigned char *m = settings->mode;
	unsigned int rotation = m[GT_ORIENTATION] == 1 ? 1 : m[GT_ORIENTATION] == 3 ? 2 : 0;
	unsigned int sum;

	cmd[0] = m[GT_GAME] ? 0x0e : 0x0f;
	cmd[1] = (rotation << 6) | (m[GT_FOLLOW] << 3) | m[GT_TAP];
	cmd[2] = (m[GT_EDGE] << 6) | (m[GT_AIM] << 3) | m[GT_STABILITY];
	sum = cmd[0] + cmd[1] + cmd[2];
	cmd[3] = sum >> 8;
	cmd[4] = sum;
}
#endif
