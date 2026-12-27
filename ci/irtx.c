// SPDX-License-Identifier: GPL-2.0-only
/* IR userspace ABI and exact PWM transfer sizing, not an emitter simulation. */
#include <stdio.h>
#include "../port/mt6877/linux/drivers/pwm/mt6877-irtx.h"

int main(void)
{
	struct mt6877_wave wave;
	const unsigned int third = (1U << 16) | 3, half = (1U << 16) | 2;

	/* All four are pointers to exactly one u32, even from 64-bit Android. */
	if (IRTX_SET_CARRIER != 0x40045200 || IRTX_GET_SOLUTION != 0x80045201 ||
	    IRTX_SET_DUTY != 0x40045202 || IRTX_SET_LED != 0x4004520a)
		return 1;
	/* Final word is never sent, and even a short trailer can't truncate DMA. */
	if (!mt6877_ir_wave(38009, third, 8, 0, &wave) || wave.duration != 227 ||
	    wave.last_word != 0 || wave.usec != 281 ||
	    !mt6877_ir_wave(38000, half, 12, 8, &wave) || wave.duration != 341 ||
	    wave.last_word != 1 || wave.usec != 842 ||
	    !mt6877_ir_wave(1000000, half, 262148, 1048576, &wave) ||
	    wave.last_word != 65535 || wave.usec != 1048576)
		return 2;
	if (mt6877_ir_wave(0, third, 8, 0, &wave) ||
	    mt6877_ir_wave(38000, 0x10000, 8, 0, &wave) ||
	    mt6877_ir_wave(38000, 3, 8, 0, &wave) ||
	    mt6877_ir_wave(38000, 0x30003, 8, 0, &wave) ||
	    mt6877_ir_wave(1, third, 8, 0, &wave) ||
	    mt6877_ir_wave(~0U, 0x1ffff, 8, 0, &wave) ||
	    mt6877_ir_wave(38000, third, 4, 0, &wave) ||
	    mt6877_ir_wave(38000, third, 9, 0, &wave) ||
	    mt6877_ir_wave(1000000, half, 262152, 0, &wave) ||
	    mt6877_ir_wave(38000, third, 8, 2000001, &wave) ||
	    mt6877_ir_wave(38000, third, 262148, 1, &wave))
		return 3;
	printf("%zu-bit consumerir: PWM periods, trailer exclusion and DMA limits passed\n",
	       sizeof(void *) * 8);
	return 0;
}
