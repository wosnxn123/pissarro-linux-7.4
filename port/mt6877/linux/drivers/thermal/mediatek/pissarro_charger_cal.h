/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PISSARRO_CHARGER_CAL_H
#define PISSARRO_CHARGER_CAL_H

/* ADC configuration and samples are in register (wire) order. Xiaomi's
 * thermal manager truncates each sensor to degrees before averaging.
 */
static inline int sc8551_adc_ready(unsigned int ctrl, unsigned int mask, int die)
{
	return (ctrl & 0x80) && !(die ? mask & 1 : ctrl & 1);
}

static inline int sc8551_die_deci_c(unsigned int hi, unsigned int lo, int *temp)
{
	/* Signed magnitude, 9 data bits at 0.5 C per count. */
	if (hi & 0x7e)
		return 0;
	*temp = (((hi & 1) << 8) | lo) * 5;
	if (hi & 0x80)
		*temp = -*temp;
	return 1;
}

static inline int ln8000_adc_ready(unsigned int ctrl, unsigned int cfg,
				   unsigned int timer, int die)
{
	/* Reject shutdown and paused results. Auto-hibernate, hibernate
	 * and normal all perform conversions. Auto-shutdown need not.
	 */
	unsigned int mode = ctrl >> 5;

	return (mode == 1 || mode == 4 || mode == 6) && !(timer & 2) &&
	       (cfg & (die ? 0x20 : 0x10));
}

static inline int ln8000_die_deci_c(unsigned int lo, unsigned int hi, int *temp)
{
	/* ADC07/08 share bits with adjacent channels. 935 = 0 C, 2.3 LSB/C. */
	int code = ((hi & 15) << 6) | (lo >> 2);

	*temp = (935 - code) * 100 / 23;
	return *temp >= -250 && *temp <= 1600;
}

static inline int pissarro_charge_temp(int jc_raw, int master, int slave, int *temp)
{
	int bbc;

	/* MT6360's offset is in degrees, not ADC counts. Use the Rely
	 * process conversion, not (raw - 80) * 1.05 from generic IIO.
	 */
	if (jc_raw <= 0 || jc_raw >= 0xffff)
		return 0;
	bbc = (jc_raw * 105 - 8000) / 100;

	if (bbc < -40 || bbc > 160)
		return 0;
	*temp = (bbc + master / 10 + slave / 10) / 3 * 1000;
	return 1;
}

#endif
