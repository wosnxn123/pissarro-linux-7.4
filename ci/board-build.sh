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
compile_tree port/mt6877/pissarro.dts dist/pissarro-base.dtb
compile_tree port/mt6877/ram-probe.dts work/ram-probe-base.dtb
compile_tree port/mt6877/pissarro.dts dist/pissarro-k16-lk-base.dtb -DPISSARRO_PANEL_LK
compile_tree port/mt6877/pissarro.dts dist/pissarro-k16-38-0c-0a-base.dtb -DPISSARRO_PANEL_K16_38_0C_0A
compile_tree port/mt6877/pissarro.dts dist/pissarro-k16-38-0e-0b-base.dtb -DPISSARRO_PANEL_K16_38_0E_0B
