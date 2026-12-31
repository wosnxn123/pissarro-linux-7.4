/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PHY_MT6877_SESSION_H
#define PHY_MT6877_SESSION_H

/* Rely charger_detect_init/release: COM + 0x18 bit 23 connects D+/D-
 * to the detector. Disconnect it before starting a USB data session.
 */
static inline unsigned int mt6877_acr6_route(unsigned int acr6, int connected)
{
	return connected ? acr6 & ~(1U << 23) : acr6 | (1U << 23);
}

/* Rely drivers/phy/mediatek/phy-mtk-ssusb-reg.h: U2PHYDTM1, COM + 0x6c.
 * Commit the source selects and all three signal levels in one MMIO write.
 * Leave IDDIG, BVALID, UART controls and unrelated test bits untouched.
 */
static inline unsigned int mt6877_dtm1_session(unsigned int dtm1, int connected)
{
	const unsigned int selects = (1U << 13) | (1U << 12) | (1U << 10);
	const unsigned int valid = (1U << 5) | (1U << 2);
	const unsigned int end = 1U << 4;

	return (dtm1 & ~(valid | end)) | selects | (connected ? valid : end);
}

#endif
