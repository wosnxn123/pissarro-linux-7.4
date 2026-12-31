# SPDX-License-Identifier: GPL-2.0-only
# Source inside ci/board.sh:check_board with each LK overlay applied.
local hap_bus=/i2c7@11d01000 hap_node hap_stock hap_clk hap_status
hap_node=$hap_bus/i2c-bus/haptic@5a
hap_stock=$hap_bus/aw8697_haptic@5a
hap_clk=$(fdtget -t i "$tree" /syscon@11d04000 phandle)
expect s /aliases i2c7 "$hap_bus"
expect s "$hap_bus" compatible mediatek,mt6877-i2c
hap_status=$(fdtget -t s "$tree" "$hap_bus" status)
[[ $hap_status == ok || $hap_status == okay ]]
expect i "$hap_bus" clock-frequency 400000
expect i "$hap_bus" clock-div 1
expect i "$hap_bus" clocks "$hap_clk 1 $infra 45"
expect i "$hap_bus" pinctrl-0 "$(fdtget -t i "$tree" /pinctrl/haptic-i2c7-pins phandle)"
expect x /pinctrl/haptic-i2c7-pins/pins-bus pinmux '8601 8701'
[[ $(fdtget -l "$tree" "$hap_bus/i2c-bus" | sort) == $'haptic@5a\npump@66' ]]
expect s "$hap_node" compatible awinic,awinic_haptic
expect x "$hap_node" reg 5a
expect i "$hap_node" pinctrl-0 "$(fdtget -t i "$tree" /pinctrl/haptic-pins phandle)"
expect x /pinctrl/haptic-pins/pins-irq pinmux 7500
expect x /pinctrl/haptic-pins/pins-irq bias-pull-up ''
expect x /pinctrl/haptic-pins/pins-reset pinmux 8b00
expect i "$hap_node" reset-gpios "$pio 139 1"
expect i "$hap_node" interrupts-extended "$pio 117 2"
# The vendor driver drives physical levels; the descriptor driver uses active-low.
expect s "$hap_stock" compatible awinic,awinic_haptic
expect x "$hap_stock" reg 5a
expect i "$hap_stock" reset-gpio "$pio 139 0"
expect i "$hap_stock" irq-gpio "$pio 117 0"
expect i "$hap_stock" vib_effect_id_boundary 10
expect i "$hap_stock" vib_effect_max 197
expect x "$hap_stock" aw8697_vib_bst_vol_ram e
expect x "$hap_stock" aw86927_vib_bst_vol_ram 47
