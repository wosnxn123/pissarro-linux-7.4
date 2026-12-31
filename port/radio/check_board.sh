# SPDX-License-Identifier: GPL-2.0-only
local host=/consys@18000000 gps=/gps@18C00000 wifi=/wifi@18000000 btif=/btif@1100c000
local domains=/power-controller@10006000/power-controller supply radio_mem
expect i "$domains/power-domain@7" reg 7
expect i "$host" power-domains "$(fdtget -t i "$tree" "$domains" phandle) 7"
expect s "$host" compatible mediatek,mt6877-consys
local radio=/mt6635@18007038
expect s "$radio" compatible xiaomi,pissarro-mt6635
expect x "$radio" reg '0 18007038 0 4'
expect i "$radio" '#thermal-sensor-cells' 0
expect i /thermal-zones/mtktswmt thermal-sensors "$(fdtget -t i "$tree" "$radio" phandle)"
expect i /thermal-zones/mtktswmt polling-delay 0
expect i "$radio" mediatek,host "$(fdtget -t i "$tree" "$host" phandle)"
expect i "$radio" mediatek,gnss "$(fdtget -t i "$tree" "$gps" phandle)"
expect i "$radio" mediatek,pmic "$(fdtget -t i "$tree" "$pmic" phandle)"
for supply in vcn13 vcn18 vcn33-1 vcn33-2; do
    expect i "$radio" "$supply-supply" "$(fdtget -t i "$tree" "$pmic/regulators/ldo_${supply/-/_}" phandle)"
done
while read -r dev name size; do
    radio_mem=/reserved-memory/$name-reserve-memory
    expect x "$radio_mem" no-map ''
    expect x "$radio_mem" size "0 $size"
    expect i "$dev" memory-region "$(fdtget -t i "$tree" "$radio_mem" phandle)"
done <<MEMORY
$host consys 780000
$wifi wifi f20000
$gps gps 100000
MEMORY
expect i "$btif" clocks "$infra 20 $infra 45"
expect s "$btif" clock-names 'btifc apdmac'
expect i "$btif" interrupts '0 202 4 0 190 4 0 191 4'
expect i /bt@18000000 interrupts '0 464 4 0 479 4 0 465 4'
expect i "$gps" interrupts '0 469 4 0 470 4 0 471 4 0 472 4 0 473 4 0 474 4 0 475 4'
expect s "$gps" reg-names 'conn_infra_base conn_gps_base status_dummy_cr tia_gps'
expect x "$wifi" reg '0 18000000 0 700000'
expect i "$wifi" interrupts '0 463 4 0 478 4'
