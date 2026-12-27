# SPDX-License-Identifier: GPL-2.0-only
# Sourced by check_board for each DTB and both overlays.
local afe=/mt6877-afe-pcm@11210000 audsys=/syscon@11210000
local islands=/power-controller@10006000/power-controller audio_id gate headset setting original
audio_id=$(fdtget -t i "$tree" "$islands" phandle)
gate=$(fdtget -t i "$tree" "$audsys" phandle)
expect i "$islands/power-domain@6" clocks "$top 149 $infra 39 $infra 34"
expect s "$islands/power-domain@6" clock-names 'audio audio-26m audio-infra'
expect s "$audsys" compatible 'mediatek,mt6877-audiosys syscon'
expect x "$audsys" reg '0 11210000 0 8'
expect i "$audsys" power-domains "$audio_id 6"
expect s "$afe" compatible mediatek,mt6877-afe
expect i "$afe" power-domains "$audio_id 6"
expect x "$afe" reg '0 11210000 0 2000'
expect i "$afe" interrupts '0 246 4'
expect i "$afe" clocks "$gate 0 $gate 2 $gate 3 $gate 6 $gate 7 $gate 8 $gate 14 $gate 15 $gate 17 $gate 18 $gate 19 $gate 20 $gate 22 $top 174 $top 167"
expect i "$afe" assigned-clock-parents "$top 67 $top 67 $top 44 $top 46 $top 44"
local group index refs
for group in 18 19; do
    refs=''
    for index in 0 2 4 6 8 10; do
        refs+="$(fdtget -t i "$tree" "$afe" pinctrl-$((index + 19 - group))) "
    done
    expect i "$afe" "pinctrl-$group" "${refs% }"
done
expect s /sound compatible xiaomi,pissarro-mt6359
expect i /sound mediatek,platform "$(fdtget -t i "$tree" "$afe" phandle)"
expect s /mt6359_snd status disabled
expect i "$pmic/audio-codec" mediatek,dmic-mode 0
headset=$pmic/accdet
expect i /sound mediatek,headset "$(fdtget -t i "$tree" "$headset" phandle)"
expect i "$headset" io-channels "$(fdtget -t i "$tree" "$pmic/mt635x-auxadc" phandle) 3"
expect i "$headset" mediatek,eint-num 0
while read -r setting original; do
    expect i "$headset" "mediatek,$setting" "$(fdtget -t i "$tree" /accdet "$original")"
done <<'HEADSET'
mic-vol accdet-mic-vol
mic-mode accdet-mic-mode
plugout-debounce accdet-plugout-debounce
pwm-deb-setting headset-mode-setting
three-key-thr headset-three-key-threshold
eint-use-ext-res eint_use_ext_res
HEADSET
