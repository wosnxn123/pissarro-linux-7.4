#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
[[ ${GITHUB_ACTIONS:-} == true ]] || exit 1
vendor=work/sources/rely
dts=$vendor/arch/arm64/boot/dts
mkdir -p work/include/generated
# Vendor DT conditionals must use the stock defconfig, not the v7.4 .config.
awk -F= '/^CONFIG_[A-Za-z0-9_]+=/ {
    if ($2 == "m") print "#define " $1 "_MODULE 1"
    else if ($2 != "n") print "#define " $1 " " ($2 == "y" ? "1" : substr($0, index($0, "=") + 1))
}' "$vendor/arch/arm64/configs/pissarro_defconfig" > work/include/generated/autoconf.h

compile_tree() {
    local input=$1 output=$2
    shift 2
    local name=${output##*/}
    cpp -nostdinc -undef -D__DTS__ -x assembler-with-cpp -Iwork/include -I"$dts" \
        -I"$dts/include" -I"$vendor/include" -Iwork/linux/include "$@" "$input" > "work/$name.dts"
    if ! dtc -@ -I dts -O dtb -o "$output" "work/$name.dts" 2> "work/logs/$name.log"; then
        grep -E 'ERROR|Error|FATAL' "work/logs/$name.log" || tail -50 "work/logs/$name.log"
        exit 1
    fi
}

compile_tree "$dts/mediatek/pissarro.dts" dist/pissarro.dtbo
for board in pissarro pissarro-k16-38-0c-0a pissarro-k16-38-0e-0b; do
    flags=()
    case $board in
        pissarro-k16-38-0c-0a)
            flags=(-DPISSARRO_PANEL_K16_38_0C_0A)
            active=panel1@0 inactive=panel2@1
            compatible='k16_38_0c_0a_dsc_vdo,lcm' ;;
        pissarro-k16-38-0e-0b)
            flags=(-DPISSARRO_PANEL_K16_38_0E_0B)
            active=panel2@1 inactive=panel1@0
            compatible='k16_38_0e_0b_dsc_vdo,lcm' ;;
    esac
    compile_tree port/mt6877/pissarro.dts "dist/$board-base.dtb" "${flags[@]}"
    tree="dist/$board.dtb"
    fdtoverlay -i "dist/$board-base.dtb" -o "$tree" dist/pissarro.dtbo
    expect() {
        local actual
        actual=$(fdtget -t "$1" "$tree" "$2" "$3")
        [[ $actual == "$4" ]] || { echo "$board: $2 $3: '$actual', expected '$4'" >&2; exit 1; }
    }
    expect s /sleep@10006000 compatible mediatek,sleep
    expect s /ufshci@11270000 compatible 'mediatek,mt6877-ufshci mediatek,mt8183-ufshci'
    expect s /mtu3_0@11201000 dr_mode peripheral
    expect s /mtu3_0@11201000 linux,udc-name musb-hdrc
    expect s /i2c0@11e00000/i2c-bus/touchscreen@5d compatible goodix,gt9896
    expect s /i2c5@11d00000/i2c-bus/pmic@34 compatible mediatek,mt6360
    expect s /i2c9@11d03000/i2c-bus/fuel-gauge@55 compatible ti,bq28z610
    expect i /i2c0@11e00000 clock-frequency 400000
    expect i /i2c0@11e00000/gt9896@5d goodix,panel-max-y 19200
    expect s /pwrap@10026000/mt6359-pmic compatible 'mediatek,mt6359 mediatek,mt6359-pmic'
    if [[ $board == pissarro ]]; then
        expect s /dsi@14013000 compatible mediatek,dsi0
    else
        expect s /dsi@14013000 compatible 'mediatek,dsi0 mediatek,mt6877-dsi'
        expect s "/dsi@14013000/$inactive" status disabled
        expect s "/dsi@14013000/$active" status okay
        expect s "/dsi@14013000/$active" compatible "$compatible"
        rail=$(fdtget -t i "$tree" /pwrap@10026000/mt6359-pmic/regulators/ldo_vibr phandle)
        expect i "/dsi@14013000/$active" vci-supply "$rail"
        expect s /m4u@14016000 compatible mediatek,mt6877-iommu-mm
    fi
    echo "$board: Rely overlay applied, board bindings present"
done
