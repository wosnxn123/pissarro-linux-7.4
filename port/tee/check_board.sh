# SPDX-License-Identifier: GPL-2.0-only
# Sourced for each LK table with the Rely and stock DTBO independently.
local spi=/spi5@11019000 fp=/spi5@11019000/fingerprint@0
local vfp=/i2c5@11d00000/i2c-bus/pmic@34/regulator/ldo1
expect s /aliases spi5 "$spi"
expect s "$spi" compatible mediatek,mt6765-spi
expect i "$spi" clocks "$top 9 $top 144 $infra 47"
expect i "$spi" interrupts '0 208 4'
expect i "$spi" mediatek,pad-select 0
expect i "$spi" pinctrl-0 "$(fdtget -t i "$tree" /pinctrl/fp-spi5 phandle)"
expect x /pinctrl/fp-spi5/pins-spi pinmux '6201 6301 6401 6501'
expect x /pinctrl/state_spi_cs/pins_cmd_dat pinmux 6301
expect s "$fp" status okay
expect s "$fp" compatible goodix,goodix-fp
expect i "$fp" reg 0
expect i "$fp" spi-max-frequency 8000000
expect i "$fp" reset-gpios "$pio 21 1"
expect i "$fp" irq-gpios "$pio 22 0"
expect i "$fp" interrupts-extended "$pio 22 1"
expect x "$fp" wakeup-source ''
expect s /fingerprint status okay
expect i /fingerprint fpc,gpio_irq "$pio 22 0"
expect x /pinctrl/state_reset_low/pins_cmd_dat pinmux 1500
expect x /pinctrl/state_eint_init/pins_cmd_dat pinmux 1600
expect i "$fp" avdd-supply "$(fdtget -t i "$tree" "$vfp" phandle)"
expect s "$vfp" regulator-name VFP
expect i "$vfp" regulator-min-microvolt 3000000
expect i "$vfp" regulator-max-microvolt 3000000
expect i "$fp" vfp-supply "$(fdtget -t i "$tree" /mt6360_ldo_dts/ldo1 phandle)"
expect s /mt6360_ldo_dts/ldo1 regulator-name VFP
