# SPDX-License-Identifier: GPL-2.0-only
# Sourced within ci/board.sh:check_board after resolving pio, pmic and infra.
local nq_bus=/i2c3@11cb0000 nq_node nq_stock nq_pin nq_clk
nq_node=$nq_bus/i2c-bus/nxp@28
nq_stock=$nq_bus/nxp@28
nq_clk=$(fdtget -t i "$tree" /syscon@11cb1000 phandle)
expect s /aliases i2c3 "$nq_bus"
expect s "$nq_bus" compatible mediatek,mt6877-i2c
expect s "$nq_bus" status okay
expect i "$nq_bus" clock-div 1
expect i "$nq_bus" clocks "$nq_clk 0 $infra 45"
expect i "$nq_bus" pinctrl-0 "$(fdtget -t i "$tree" /pinctrl/nq-i2c3-pins phandle)"
expect x /pinctrl/nq-i2c3-pins/pins-bus pinmux 'ba01 bb01'
[[ $(fdtget -l "$tree" "$nq_bus/i2c-bus") == nxp@28 ]]
expect s "$nq_node" compatible qcom,nq-nci
expect x "$nq_node" reg 28
expect i "$nq_node" interrupts-extended "$pio 11 4"
expect x "$nq_node" wakeup-source ''
expect i "$nq_node" xiaomi,pmic "$(fdtget -t i "$tree" "$pmic" phandle)"
expect s "$nq_node" pinctrl-names 'default sleep'
expect i "$nq_node" pinctrl-0 "$(fdtget -t i "$tree" /pinctrl/nq-pins phandle)"
expect i "$nq_node" pinctrl-1 "$(fdtget -t i "$tree" /pinctrl/nq-sleep-pins phandle)"
expect x /pinctrl/nq-pins/pins-clkreq pinmux 7302
expect x /pinctrl/nq-pins/pins-clkreq bias-pull-up ''
expect x /pinctrl/nq-sleep-pins/pins-clkreq pinmux 7302
expect x /pinctrl/nq-sleep-pins/pins-clkreq bias-pull-down ''
# Both LK overlays retain the original controller as a direct child.
expect s "$nq_stock" compatible qcom,nq-nci
expect i "$nq_stock" qcom,nq-clkreq "$pio 115 0"
expect i "$nq_stock" qcom,nq-irq "$pio 11 0"
expect i "$nq_stock" qcom,nq-ven "$pio 8 0"
expect i "$nq_stock" qcom,nq-firm "$pio 10 0"
for nq_pin in irq ven firm; do
    expect i "$nq_node" "$nq_pin-gpios" "$(fdtget -t i "$tree" "$nq_stock" "qcom,nq-$nq_pin")"
done
