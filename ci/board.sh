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
boards=(pissarro pissarro-k16-lk pissarro-k16-38-0c-0a pissarro-k16-38-0e-0b)
compile_tree port/mt6877/pissarro.dts dist/pissarro-base.dtb
compile_tree port/mt6877/ram-probe.dts work/ram-probe-base.dtb
compile_tree port/mt6877/pissarro.dts dist/pissarro-k16-lk-base.dtb -DPISSARRO_PANEL_LK
compile_tree port/mt6877/pissarro.dts dist/pissarro-k16-38-0c-0a-base.dtb -DPISSARRO_PANEL_K16_38_0C_0A
compile_tree port/mt6877/pissarro.dts dist/pissarro-k16-38-0e-0b-base.dtb -DPISSARRO_PANEL_K16_38_0E_0B

# The Xiaomi full OTA is several GiB. Read just the 12020-byte dtbo operation;
# no stock firmware is placed in dist, diagnostics or Actions caches.
curl -fsSL --retry 3 --retry-max-time 120 --max-filesize 12020 --range 39202616-39214635 \
    -o work/stock.dtbo.xz "$PISSARRO_OTA"
python3 ci/dt_table.py

check_usb_path() {
    local bus=/i2c9@11d03000 usb=/mtu3_0@11201000 pio chg=/i2c5@11d00000/i2c-bus/pmic@34/charger
    local xm=$bus/i2c-bus/detector@35 legacy=$bus/xmusb350@35
    pio=$(fdtget -t i "$tree" /pinctrl phandle)
    expect s "$bus" status okay
    expect s "$legacy" compatible xmusb350
    expect i "$legacy" xmusb350_irq_gpio "$pio 118 0"
    expect i "$legacy" xmusb350_rst_gpio "$pio 158 0"
    expect s "$xm" compatible xiaomi,pissarro-xmusb350
    expect x "$xm" reg "$(fdtget -t x "$tree" "$legacy" reg)"
    expect i "$xm" interrupts-extended "$pio 118 2"
    expect x "$xm" wakeup-source ''
    expect i "$xm" power-supplies "$(fdtget -t i "$tree" "$chg" phandle)"
    expect i "$xm" pinctrl-0 "$(fdtget -t i "$tree" /pinctrl/xmusb-pins phandle)"
    expect x /pinctrl/xmusb-pins/pins-irq pinmux 7600
    expect x /pinctrl/xmusb-pins/pins-reset pinmux 9e00
    expect x /pinctrl/xmusb-pins/pins-reset output-low ''
    expect x /pinctrl/i2c9-pins/pins-bus pinmux '9301 9401'
    expect i "$usb" extcon "$(fdtget -t i "$tree" "$xm" phandle)"
}

check_board() {
    local board=$1 tree=$2 rail infra
    expect() {
        local actual
        actual=$(fdtget -t "$1" "$tree" "$2" "$3")
        [[ $actual == "$4" ]] || { echo "$board: $2 $3: '$actual', expected '$4'" >&2; exit 1; }
    }
    expect s /sleep@10006000 compatible mediatek,sleep
    expect s /hwrng compatible 'mediatek,mt6877-rng mediatek,mt67xx-rng'
    expect s /dramc@10230000 compatible 'mediatek,mt6877-dramc mediatek,common-dramc'
    expect s /emicen@10219000 compatible 'mediatek,mt6877-emicen mediatek,common-emicen'
    expect s /scp@10500000 compatible mediatek,scp
    expect s /adsp_common@10800000 compatible mediatek,adsp_common
    expect s /adsp_core0@10820000 compatible mediatek,adsp_core_0
    # LK locates the MD1 HIF at this path and inserts ccci,modem_info_v2
    # at boot. The base and overlays must never supply stale boot addresses.
    expect s /mddriver compatible mediatek,mddriver
    expect i /mddriver mediatek,mdhif_type 6
    expect i /mddriver mediatek,md_id 0
    expect x /mddriver reg '0 10209000 0 1000 0 1020a000 0 1000'
    expect i /mddriver interrupts '0 110 1 0 238 4 0 239 4'
    expect x /dpmaif@10014000 reg '0 10014000 0 1000 0 1022d000 0 1000 0 1022c000 0 1000 0 1022e000 0 1000'
    expect i /dpmaif@10014000 interrupts '0 253 4'
    expect i /dpmaif@10014000 mediatek,dpmaif_capability 14
    expect i /amms_control interrupts '0 295 1'
    expect i /md1_sim1_hot_plug_eint interrupts '0 8'
    expect i /md1_sim1_hot_plug_eint debounce '0 50000'
    expect i /md1_sim1_hot_plug_eint src_pin '0 1'
    expect i /md1_sim2_hot_plug_eint interrupts '1 8'
    expect i /md1_sim2_hot_plug_eint debounce '1 50000'
    expect i /md1_sim2_hot_plug_eint src_pin '1 2'
    if fdtget "$tree" /chosen ccci,modem_info_v2 &>/dev/null; then
        echo 'Unexpected fixed modem boot tag' >&2
        exit 1
    fi
    expect s / compatible 'xiaomi,pissarro mediatek,mt6877 mediatek,MT6877'
    expect s / model 'Xiaomi Redmi Note 11 Pro (pissarro)'
    infra=$(fdtget -t i "$tree" /syscon@10001000 phandle)
    expect i /syscon@10001000 '#reset-cells' 1
    local pwm=/pwm@10048000
    expect s "$pwm" compatible xiaomi,pissarro-irtx-pwm
    expect x "$pwm" reg '0 10048000 0 1000'
    expect i "$pwm" mediatek,infracfg "$infra"
    expect i "$pwm" interrupts '0 254 4'
    expect i "$pwm" clocks "$infra 10 $infra 11 $infra 12 $infra 13 $infra 9 $infra 14"
    expect s "$pwm" clock-names 'PWM1-main PWM2-main PWM3-main PWM4-main PWM-HCLK-main PWM-main'
    expect s "$pwm" pinctrl-names 'default transmit'
    expect i "$pwm" pinctrl-0 "$(fdtget -t i "$tree" /pinctrl/ir-idle phandle)"
    expect i "$pwm" pinctrl-1 "$(fdtget -t i "$tree" /pinctrl/ir-tx phandle)"
    expect x /pinctrl/ir-idle/pins-output output-low ''
    expect i /irtx_pwm pwm_ch 0
    expect i /irtx_pwm pwm_data_invert 0
    expect s /irtx_pwm status okay
    expect x /pinctrl/ir-idle/pins-output pinmux "$(fdtget -t x "$tree" /pinctrl/irtx_gpio_led_def@gpio107/pins_cmd_dat pinmux)"
    expect x /pinctrl/ir-tx/pins-output pinmux "$(fdtget -t x "$tree" /pinctrl/irtx_gpio_led_set@gpio107/pins_cmd_dat pinmux)"
    expect s /aliases bootdevice /ufshci@11270000
    expect s /ufshci@11270000 compatible mediatek,mt6877-ufshci
    expect x /ufshci@11270000 reg '0 11270000 0 2300'
    expect s /ufshci@11270000 clock-names 'ufs-clk ufs-unipro-clk ufs-mp-clk ufs-crypto-clk'
    expect i /ufshci@11270000 clocks "$infra 49 $infra 43 $infra 44 $infra 50"
    expect i /ufshci@11270000 freq-table-hz '0 0 0 0 0 0 0 0'
    expect i /ufshci@11270000 resets "$infra 0 $infra 1 $infra 2"
    expect s /ufshci@11270000 reset-names 'hci_rst unipro_rst crypto_rst'
    expect i /ufshci@11270000 lanes-per-direction 2
    expect i /ufshci@11270000 limit-hs-gear 4
    expect x /ufshci@11270000 mediatek,ufs-broken-vcc ''
    expect x /ufshci@11270000 mediatek,ufs-disable-mcq ''
    expect i /ufshci@11270000 mediatek,auto-hibern8-timer 10
    expect i /ufshci@11270000 mediatek,rpm-autosuspend-delay 2000
    expect x /ufs_mphy@11fa0000 reg '0 11fa0000 0 c000'
    if fdtget "$tree" /ufshci@11270000 phys 2>/dev/null; then
        echo 'Unexpected M-PHY override; MT6877 uses LK handoff' >&2
        exit 1
    fi
    local lvts=/therm_ctrl@1100b000 cpu_zone=/thermal-zones/mtktscpu cpu cluster id idle cooling=''
    expect s "$lvts" compatible mediatek,mt6877-lvts
    expect x "$lvts" reg '0 1100b000 0 300 0 11278000 0 200'
    expect s "$lvts" reg-names 'ap mcu'
    expect i "$lvts" clocks "$infra 7"
    expect i "$cpu_zone" thermal-sensors "$(fdtget -t i "$tree" "$lvts" phandle)"
    expect i "$cpu_zone/trips/critical" temperature 117000
    expect i "$cpu_zone/trips/passive" temperature 57000
    local mcu=/mcupm@c540000 dvfs=/dvfsp@0011bc00 power_id cpufreq_cooling=''
    power_id=$(fdtget -t i "$tree" "$mcu" phandle)
    expect s "$mcu" compatible 'mediatek,mt6877-mcupm mediatek,mcupm'
    expect i "$mcu" '#performance-domain-cells' 1
    expect i "$mcu" mediatek,dvfsp "$(fdtget -t i "$tree" "$dvfs" phandle)"
    expect i "$mcu" mediatek,apmixedsys "$(fdtget -t i "$tree" /syscon@1000C000 phandle)"
    expect i "$mcu" mediatek,mcucfg "$(fdtget -t i "$tree" /mcucfg1@0c530000 phandle)"
    expect x "$dvfs" reg '0 11bc00 0 1400 0 11bc00 0 1400'
    expect i "$dvfs" state 1
    expect i "$dvfs" change_flag 0
    expect i "$mcu" interrupts '0 24 4 0 25 4 0 26 4 0 27 4 0 28 4 0 29 4 0 30 4 0 31 4'
    local -a mb_regs mb_names
    read -ra mb_regs <<< "$(fdtget -t x "$tree" "$mcu" reg)"
    read -ra mb_names <<< "$(fdtget -t s "$tree" "$mcu" reg-names)"
    [[ ${mb_regs[*]:4:24} == '0 c55fb00 0 a0 0 c562004 0 4 0 c562018 0 4 0 c562000 0 4 0 c562010 0 4 0 c55fba0 0 a0' ]]
    [[ ${mb_names[*]:1:6} == 'mbox0_base mbox0_set mbox0_clr mbox0_send mbox0_recv mbox1_base' ]]
    for id in 000 001 002 003 004 005 100 101; do
        cpu=/cpus/cpu@$id
        if [[ $id == 1* ]]; then
            cluster=b
            expect s "$cpu" compatible arm,cortex-a78
            expect i "$cpu" capacity-dmips-mhz 927
        else
            cluster=l
            expect s "$cpu" compatible arm,cortex-a55
            expect i "$cpu" capacity-dmips-mhz 269
        fi
        expect s "$cpu" enable-method psci
        expect i "$cpu" performance-domains "$power_id ${id:0:1}"
        expect i "$cpu" '#cooling-cells' 2
        cpufreq_cooling+="$(fdtget -t i "$tree" "$cpu" phandle) 0 15 "
        expect i "/cpus/cpu-map/cluster${id:0:1}/core${id:2}" cpu "$(fdtget -t i "$tree" "$cpu" phandle)"
        idle=/cpus/idle-states/cpuoff_$cluster
        expect s "$idle" compatible arm,idle-state
        expect x "$idle" arm,psci-suspend-param 10001
        expect i "$cpu" cpu-idle-states "$(fdtget -t i "$tree" "$idle" phandle)"
        cooling+="$(fdtget -t i "$tree" "$cpu/thermal-idle" phandle) 0 80 "
    done
    expect i "$cpu_zone/cooling-maps/map0" cooling-device "${cooling% }"
    expect i "$cpu_zone/cooling-maps/frequency" cooling-device "${cpufreq_cooling% }"
    expect i "$cpu_zone/cooling-maps/frequency" trip "$(fdtget -t i "$tree" "$cpu_zone/trips/passive" phandle)"
    local adc sensor zone index channel trip
    adc=$(fdtget -t i "$tree" /auxadc@11001000 phandle)
    expect s /auxadc@11001000 compatible mediatek,mt6877-auxadc
    expect i /auxadc@11001000 clocks "$infra 25"
    expect i /auxadc@11001000 mediatek,cali-efuse-index 113
    expect i /auxadc@11001000 mediatek,cali-en-bit 20
    expect i /auxadc@11001000 mediatek,cali-ge-bit 10
    expect i /auxadc@11001000 mediatek,cali-oe-bit 0
    expect s /thermal-sensor6 thermal_rename charger_therm
    while read -r index channel zone trip; do
        sensor=/thermal-sensor$index
        expect s "$sensor" compatible generic-adc-thermal
        expect i "$sensor" io-channels "$adc $channel"
        expect i "/thermal-zones/$zone" thermal-sensors "$(fdtget -t i "$tree" "$sensor" phandle)"
        if [[ -n $trip ]]; then
            expect i "/thermal-zones/$zone/trips/critical" temperature "$trip"
        fi
    done <<'THERMISTORS'
1 0 mtktsAP 100000
2 1 mtktsbtsmdpa 120000
3 2 mtktsbtsnrpa 120000
4 4 quiet_therm
6 7 charger_therm
7 6 wifi_therm
8 8 flash_therm
THERMISTORS
    # 100 kOhm at 25 C, 22.224 kOhm at 60 C and 2.522 kOhm at 125 C.
    fdtget -t i "$tree" /thermal-sensor1 temperature-lookup-table | awk '
        NF % 2 { exit 1 }
        {
            for (i=1; i<NF; i+=2) {
                if (i>1 && ($i <= $(i-2) || $(i+1) >= $(i-1))) exit 1
                mv[$i] = $(i+1)
            }
            if (mv[25000] != 900 || mv[60000] != 327 || mv[125000] != 44) exit 1
        }'
    expect s /mtu3_0@11201000 dr_mode peripheral
    expect s /mtu3_0@11201000 linux,udc-name musb-hdrc
    local u2=/t-phy@11e40000/usb-phy@0
    expect x "$u2" reg '0 700'
    expect x "$u2" mediatek,external-vbus ''
    expect i /mtu3_0@11201000 phys "$(fdtget -t i "$tree" "$u2" phandle) 3"
    check_usb_path
    expect s /mtu3_0@11201000 maximum-speed high-speed
    expect s /mtu3_0@11201000 interrupt-names device
    expect i /mtu3_0@11201000 interrupts '0 128 4'
    local touch=/i2c0@11e00000/i2c-bus/touchscreen@5d legacy=/i2c0@11e00000/gt9896@5d preset values=''
    expect s "$touch" compatible goodix,gt9896
    expect x "$touch" wakeup-source ''
    for preset in 1 2 3; do
        values+="$(fdtget -t i "$tree" "$legacy" goodix,touch-game-param-config$preset) "
    done
    expect bi "$touch" xiaomi,game-presets "${values% }"
    expect i "$touch" touchscreen-size-x 8641
    expect i "$touch" touchscreen-size-y 19201
    expect s /i2c5@11d00000/i2c-bus/pmic@34 compatible mediatek,mt6360
    expect s /i2c5@11d00000/i2c-bus/pmic@34/charger compatible mediatek,mt6360-chg
    expect s /i2c5@11d00000/i2c-bus/pmic@34/charger status okay
    expect s /i2c5@11d00000/i2c-bus/pmic@34/tcpc status disabled
    local jc=/i2c5@11d00000/i2c-bus/pmic@34/adc mainbus=/i2c11@11281000 auxbus=/i2c7@11d01000 pumpbus
    expect s "$jc" compatible mediatek,mt6360-adc
    expect s "$jc" status okay
    expect s /aliases i2c11 "$mainbus"
    expect s "$mainbus" compatible mediatek,mt6877-i2c
    expect i "$mainbus" clocks "$(fdtget -t i "$tree" /syscon@11282000 phandle) 1 $infra 45"
    expect i "$mainbus" pinctrl-0 "$(fdtget -t i "$tree" /pinctrl/pump-i2c11-pins phandle)"
    expect x /pinctrl/pump-i2c11-pins/pins-bus pinmux '3e02 3f02'
    [[ $(fdtget -l "$tree" "$mainbus/i2c-bus") == pump@66 ]]
    for pumpbus in "$mainbus" "$auxbus"; do
        expect i "$pumpbus" clock-frequency 400000
        expect i "$pumpbus" clock-div 1
        expect s "$pumpbus/i2c-bus/pump@66" compatible xiaomi,pissarro-pump
        expect x "$pumpbus/i2c-bus/pump@66" reg '66 51'
    done
    expect x "$auxbus/i2c-bus/pump@66" xiaomi,secondary ''
    if fdtget "$tree" "$mainbus/i2c-bus/pump@66" xiaomi,secondary 2>/dev/null; then return 1; fi
    expect x "$mainbus/sc8551_i2c11@66" reg 66
    expect x "$auxbus/sc8551_i2c7@66" reg 66
    expect s "$mainbus/ln8000@51" compatible lionsemi,ln8000
    expect s "$auxbus/ln8000-secondary@51" compatible lionsemi,ln8000-secondary
    expect i /charger-thermal io-channels "$(fdtget -t i "$tree" "$jc" phandle) 8"
    expect i /charger-thermal master-supply "$(fdtget -t i "$tree" "$mainbus/i2c-bus/pump@66" phandle)"
    expect i /charger-thermal slave-supply "$(fdtget -t i "$tree" "$auxbus/i2c-bus/pump@66" phandle)"
    expect i /thermal-zones/mtktscharger thermal-sensors "$(fdtget -t i "$tree" /charger-thermal phandle)"
    expect i /thermal-zones/mtktscharger/trips/critical temperature 120000
    expect i /thermal-zones/mtktscharger polling-delay 2000
    expect s /i2c9@11d03000/i2c-bus/fuel-gauge@55 compatible xiaomi,pissarro-gauge
    expect x /i2c9@11d03000/i2c-bus/fuel-gauge@55 reg 55
    expect i /i2c9@11d03000 clock-frequency 400000
    expect i /i2c0@11e00000 clock-frequency 400000
    expect i /i2c0@11e00000/gt9896@5d goodix,panel-max-y 19200
    local wrap=/pwrap@10026000 top pio
    top=$(fdtget -t i "$tree" /syscon@10000000 phandle)
    pio=$(fdtget -t i "$tree" /pinctrl phandle)
    expect i "$touch" interrupts-extended "$pio 14 2"
    expect i "$touch" reset-gpios "$pio 15 1"
    expect s "$wrap" compatible mediatek,mt6877-pwrap
    expect x "$wrap" reg '0 10026000 0 1000 0 10028000 0 1000'
    expect s "$wrap" reg-names 'pwrap spi_mst'
    expect i "$wrap" interrupts '0 264 4'
    expect i "$wrap" clocks "$infra 1 $infra 0 $top 150 $top 75"
    expect s "$wrap/mt6359-pmic" compatible 'mediatek,mt6359 mediatek,mt6359-pmic'
    expect i "$wrap/mt6359-pmic" interrupt-parent "$pio"
    expect i "$wrap/mt6359-pmic" interrupts '122 4'
    local pmic="$wrap/mt6359-pmic" keypad
    local pack=/i2c9@11d03000/i2c-bus/fuel-gauge@55 pmic_adc therm_id
    expect i "$pack" '#thermal-sensor-cells' 0
    expect i /thermal-zones/mtktsbattery thermal-sensors "$(fdtget -t i "$tree" "$pack" phandle)"
    expect i /thermal-zones/mtktsbattery polling-delay 1000
    expect i /thermal-zones/mtktsbattery/trips/critical temperature 60000
    expect s /thermal-zones/mtktsbattery/trips/critical type critical
    pmic_adc=$(fdtget -t i "$tree" "$pmic/mt635x-auxadc" phandle)
    expect s "$pmic/mt635x-auxadc" compatible mediatek,mt6359-auxadc
    expect s /pmic-thermal compatible xiaomi,pissarro-mt6359p-thermal
    expect i /pmic-thermal mediatek,pmic "$(fdtget -t i "$tree" "$pmic" phandle)"
    expect i /pmic-thermal '#thermal-sensor-cells' 1
    expect s /pmic-thermal io-channel-names 'chip vcore vproc vgpu tsx dcxo'
    expect i /pmic-thermal io-channels "$pmic_adc 2 $pmic_adc 9 $pmic_adc 10 $pmic_adc 11 $pmic_adc 5 $pmic_adc 7"
    therm_id=$(fdtget -t i "$tree" /pmic-thermal phandle)
    index=0
    for zone in mtktspmic mt6359vcore mt6359vproc mt6359vgpu mt6359tsx mt6359dcxo; do
        expect i "/thermal-zones/$zone" thermal-sensors "$therm_id $index"
        if ((index < 4)); then
            expect i "/thermal-zones/$zone" polling-delay 1000
            expect i "/thermal-zones/$zone/trips/critical" temperature 150000
            expect s "/thermal-zones/$zone/trips/critical" type critical
        fi
        ((++index))
    done
    source port/tee/check_board.sh
    source port/nfc/check_board.sh
    source port/haptic/check_board.sh
    source port/audio/check_board.sh
    source port/radio/check_board.sh
    expect s "$pmic/keys" compatible 'mediatek,mt6359p-keys mediatek,mt6359-keys'
    expect i "$pmic/keys" mediatek,long-press-mode 1
    expect i "$pmic/keys" power-off-time-sec 8
    expect i "$pmic/keys/power-key" linux,keycodes 116
    expect x "$pmic/keys/power-key" wakeup-source ''
    expect i "$pmic/keys/home-key" linux,keycodes 115
    expect s "$pmic/mt6359_rtc" compatible 'xiaomi,pissarro-rtc mediatek,mt6359-rtc mediatek,mt6358-rtc'
    expect x "$pmic/mt6359_rtc" base 580
    expect i "$pmic/mt6359_rtc" interrupt-parent "$(fdtget -t i "$tree" "$pmic" phandle)"
    expect i "$pmic/mt6359_rtc" interrupts '64 0'
    keypad=$(fdtget -t s "$tree" /__symbols__ keypad)
    expect s "$keypad" compatible mediatek,mt6779-keypad
    expect i "$keypad" interrupts '0 106 1'
    expect i "$keypad" linux,keymap 114
    expect i "$keypad" mediatek,keys-per-group 1
    expect i "$keypad" debounce-delay-ms 32
    expect i "$keypad" mediatek,kpd-key-debounce 1024
    expect s /toprgu@10007000 compatible 'mediatek,mt6877-wdt mediatek,mt6589-wdt mediatek,toprgu'
    expect x /toprgu@10007000 reg '0 10007000 0 1000'
    expect i /toprgu@10007000 interrupts '0 109 4'
    expect i /toprgu@10007000 timeout-sec 31
    expect i /interrupt-controller '#interrupt-cells' 3
    expect x /interrupt-controller reg '0 c000000 0 40000 0 c040000 0 200000'
    expect i /timer clock-frequency 13000000
    expect s /psci method smc
    expect s /reserved-memory/zmc-default compatible mediatek,zone_movable_cma
    expect x /reserved-memory/zmc-default size '0 35000000'
    expect x /reserved-memory/zmc-default reusable ''
    expect x /reserved-memory/soter-shared-mem size '0 c00000'
    expect s /reserved-memory/soter-shared-mem compatible microtrust,shared_mem
    expect x /reserved-memory/soter-shared-mem alignment '0 1000000'
    expect x /reserved-memory/soter-shared-mem alloc-ranges '0 40000000 0 50000000'
    expect x /reserved-memory/soter-shared-mem no-map ''
    expect s /utos compatible microtrust,utos
    expect i /utos interrupts '0 117 1 0 118 1'
    expect x /reserved-memory/reserve-memory-mcupm_share size '0 610000'
    expect x /reserved-memory/reserve-memory-sspm_share size '0 510000'
    expect x /reserved-memory/reserve-memory-scp_share size '0 320000'
    expect x /reserved-memory/reserve-memory-scp_share alignment '0 1000000'
    expect x /reserved-memory/reserve-memory-scp_share alloc-ranges '0 50000000 0 40000000'
    expect x /reserved-memory/reserve-memory-scp_share no-map ''
    expect x /reserved-memory/reserve-memory-adsp_share size '0 1000000'
    # These split values are placeholders in the DTBO, not evidence of a panel.
    expect s /chosen atag,videolfb-lcmname td4330_fhdp_dsi_cmd_auo_rt4831_drv
    expect i /chosen atag,videolfb-islcm_inited 0
    if [[ $board == pissarro ]]; then
        expect s /dsi@14013000 compatible mediatek,dsi0
    else
        expect s /dsi@14013000 compatible 'mediatek,dsi0 mediatek,mt6877-dsi'
        local dsi=/dsi@14013000 link panel variant compatible
        link=$(fdtget -t i "$tree" "$dsi/ports/port/endpoint" phandle)
        # Before LK patches it, the graph always routes to the first panel.
        expect i "$dsi/ports/port/endpoint" remote-endpoint "$(fdtget -t i "$tree" "$dsi/panel1@0/port/endpoint" phandle)"
        if [[ $board == pissarro-k16-lk ]]; then
            expect x "$dsi" xiaomi,lk-panel-selection ''
        elif fdtget "$tree" "$dsi" xiaomi,lk-panel-selection 2>/dev/null; then
            echo "$board: unexpected automatic panel selection" >&2
            exit 1
        fi
        rail=$(fdtget -t i "$tree" /pwrap@10026000/mt6359-pmic/regulators/ldo_vibr phandle)
        while read -r panel variant compatible; do
            expect s "$dsi/$panel" compatible "$compatible"
            expect i "$dsi/$panel/port/endpoint" remote-endpoint "$link"
            if [[ $board == pissarro-k16-lk || $board == pissarro-k16-38-"$variant" ]]; then
                expect s "$dsi/$panel" status okay
                expect i "$dsi/$panel" vci-supply "$rail"
                expect i "$dsi/$panel" vddi-enable-gpios "$pio 108 0"
                expect i "$dsi/$panel" reset-gpios "$pio 40 0"
            else
                expect s "$dsi/$panel" status disabled
            fi
        done <<'PANELS'
panel1@0 0c-0a k16_38_0c_0a_dsc_vdo,lcm
panel2@1 0e-0b k16_38_0e_0b_dsc_vdo,lcm
PANELS
        expect s /m4u@14016000 compatible mediatek,mt6877-iommu-mm
        local mm m4u
        mm=$(fdtget -t i "$tree" /syscon@14000000 phandle)
        m4u=$(fdtget -t i "$tree" /m4u@14016000 phandle)
        expect s /m4u@14016000 clock-names bclk
        expect i /m4u@14016000 clocks "$mm 21"
        expect i /disp_ovl0@14005000 iommus "$m4u 2 $m4u 1"
        expect i /disp_rdma0@14007000 iommus "$m4u 34"
        expect i /disp_postmask0@1400e000 iommus "$m4u 0"
        local gpu=/mali@13000000 pd=/power-controller@10006000/power-controller mfgcfg gpu_rail pd_id
        pd_id=$(fdtget -t i "$tree" "$pd" phandle)
        mfgcfg=$(fdtget -t i "$tree" /syscon@13fbf000 phandle)
        gpu_rail=$(fdtget -t i "$tree" "$pmic/regulators/buck_vproc2" phandle)
        expect i "$pd" access-controllers "$infra"
        expect i "$pd/power-domain@0" domain-supply "$gpu_rail"
        for id in 2 3 4 5; do
            expect i "$pd/power-domain@0/power-domain@1/power-domain@$id" reg "$id"
        done
        expect s "$gpu" compatible 'mediatek,mt6877-mali arm,mali-valhall-jm'
        expect x "$gpu" reg '0 13000000 0 4000'
        expect i "$gpu" interrupts '0 455 4 0 454 4 0 453 4'
        expect s "$gpu" interrupt-names 'job mmu gpu'
        expect i "$gpu" clocks "$mfgcfg 0"
        expect i "$gpu" mediatek,mfgcfg "$mfgcfg"
        expect i "$gpu" mali-supply "$gpu_rail"
        expect i "$gpu" mem-supply "$(fdtget -t i "$tree" "$pmic/regulators/ldo_vsram_md" phandle)"
        expect i "$gpu" power-domains "$pd_id 2 $pd_id 3 $pd_id 4 $pd_id 5"
        expect s "$gpu" power-domain-names 'core0 core1 core2 core3'
    fi
}

# Audit all M4U clients inherited from the vendor base, not just the devices
# handled by new drivers. Both overlay results must leave the same set active.
check_clients() {
    local board=$1 tree=$2 m4u node i
    local -a nodes iommu_props status_props ids states active=()
    m4u=$(fdtget -t i "$tree" /m4u@14016000 phandle)
    mapfile -t nodes < <(fdtget -l "$tree" /)
    for node in "${nodes[@]}"; do
        iommu_props+=("/$node" iommus)
        status_props+=("/$node" status)
    done
    mapfile -t ids < <(fdtget -d none -t i "$tree" "${iommu_props[@]}")
    mapfile -t states < <(fdtget -d okay -t s "$tree" "${status_props[@]}")
    [[ ${#ids[@]} == "${#nodes[@]}" && ${#states[@]} == "${#nodes[@]}" ]]
    for i in "${!nodes[@]}"; do
        if [[ ${ids[i]} == "$m4u "* && ${states[i]} =~ ^ok(ay)?$ ]]; then
            active+=("${nodes[i]}")
        fi
    done
    local expected=''
    if [[ $board != pissarro ]]; then
        expected='disp_ovl0@14005000 disp_rdma0@14007000 disp_postmask0@1400e000'
    fi
    [[ ${active[*]} == "$expected" ]] || { echo "Unexpected M4U clients: ${active[*]}" >&2; exit 1; }
}

for board in "${boards[@]}"; do
    fdtoverlay -i "work/$board-base.dtb" -o "dist/$board.dtb" dist/pissarro.dtbo
    check_board "$board" "dist/$board.dtb"
    fdtoverlay -i "work/$board-base.dtb" -o "work/$board-stock.dtb" work/stock.dtbo
    check_board "$board" "work/$board-stock.dtb"
    check_clients "$board" "dist/$board.dtb"
    check_clients "$board" "work/$board-stock.dtb"
    echo "$board: LK table + Rely and stock OS1.0.24.0.TKTCNXM overlays verified"
done

# An LK overlay is applied after our base. Check both complete merges,
# especially the adapters which Xiaomi's DTBO explicitly re-enables.
for source in rely stock; do
    overlay=dist/pissarro.dtbo
    if [[ $source == stock ]]; then overlay=work/stock.dtbo; fi
    tree="work/ram-probe-$source.dtb"
    fdtoverlay -i work/ram-probe-base.dtb -o "$tree" "$overlay"
    board="RAM-only $source"
    expect x / xiaomi,ram-probe ''
    expect s /mtu3_0@11201000 status okay
    expect s /mtu3_0@11201000 linux,udc-name musb-hdrc
    expect s /mtu3_0@11201000 dr_mode peripheral
    expect s /i2c5@11d00000/i2c-bus/pmic@34/charger status okay
    check_usb_path
    if fdtget "$tree" /aliases bootdevice &>/dev/null; then exit 1; fi
    for host in ufshci@11270000 msdc@11230000 msdc@11240000; do
        if fdtget "$tree" "/$host" compatible &>/dev/null; then exit 1; fi
    done
    expect s /mcupm@c540000 compatible mediatek,mcupm
    for id in 000 001 002 003 004 005 100 101; do
        if fdtget "$tree" "/cpus/cpu@$id" performance-domains &>/dev/null; then exit 1; fi
    done
    for node in ufshci@11270000 msdc@11230000 msdc@11240000 ufs_mphy@11fa0000 utos \
                mcupm@c540000 dvfsp@0011bc00 \
                mt6635@18007038 consys@18000000 btif@1100c000 spi5@11019000 mali@13000000 \
                mt6877-afe-pcm@11210000 sound pwm@10048000 i2c0@11e00000/i2c-bus/touchscreen@5d \
                i2c3@11cb0000/i2c-bus/nxp@28 i2c7@11d01000/i2c-bus/haptic@5a; do
        expect s "/$node" status disabled
    done
    check_clients pissarro "$tree"
    echo "$board: no UFS, MSDC, uTOS, display or radio driver activation; USB peripheral retained"
done
