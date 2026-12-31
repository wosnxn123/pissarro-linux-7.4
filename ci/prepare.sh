#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
[[ ${GITHUB_ACTIONS:-} == true ]] || { echo 'Use GitHub Actions for this build.' >&2; exit 1; }
mkdir -p work/logs work/linux dist
cp work/sources/revisions dist/sources
echo 'df84946a4ed73cf1a180ba0e277663cf6876ad670d8edc6d82998c9ac1706cbe  work/sources/linux-7.4.tar.gz' | sha256sum -c -
tar -xzf work/sources/linux-7.4.tar.gz --strip-components=1 -C work/linux
# Keep git apply rooted at the extracted kernel, not the enclosing port repository.
git -C work/linux init -q
printf '%s\n' "port $GITHUB_SHA" >> dist/sources

# Keep ACK's wire and disk formats. The port provides its own adapter to
# Linux 7.4's fs-verity code instead of ACK's unsigned-only verity.c.
(cd work/sources/common && sha256sum -c ../incfs.sha256)
mkdir -p work/linux/fs/incfs
cp work/sources/common/fs/incfs/{Kconfig,Makefile,*.h,data_mgmt.c,format.c,integrity.c,main.c,pseudo_files.c,sysfs.c,vfs.c} work/linux/fs/incfs/
cp work/sources/common/include/uapi/linux/incrementalfs.h work/linux/include/uapi/linux/

apply_patch() {
    local file=$1
    shift
    echo "Applying ${file#"$PWD"/} $*"
    git -C work/linux apply --exclude='arch/arm64/boot/dts/*' "$@" "$file"
}

# Keep the DDK's private compatibility headers out of the global include path.
kbase=drivers/gpu/arm/bifrost
mkdir -p "work/linux/$kbase"
cp -a "work/sources/bifrost/$kbase/." "work/linux/$kbase/"
cp -a work/sources/bifrost/include "work/linux/$kbase/"

# Only uTOS 400 is selected by the shipping 4.14 kernel. Use its private
# GP protocol and names without replacing the upstream Linux TEE subsystem.
utos=drivers/misc/mediatek/teei/400
mkdir -p "work/linux/$utos"
cp -a "work/sources/rely/$utos/." "work/linux/$utos/"

# Only kernel sources go into the radio subtree. The firmware and factory
# settings stay on the device's verified vendor partition.
mtk=drivers/misc/mediatek
for component in btif connectivity; do
    radio="$mtk/$component"
    mkdir -p "work/linux/$radio"
    (cd "work/sources/rely/$radio" && find . -type f \
        \( -name '*.c' -o -name '*.h' -o -name Makefile -o -name Kbuild \) -print0 | tar -cf - --null -T -) |
        tar -xf - -C "work/linux/$radio"
    find "work/linux/$radio" -type f -exec sed -i 's/\r$//' {} +
done

# Use only MT6877's B25G tables. The PVT header calls this array MT6833
# even in the MT6877 directory. Compare it with the separate AP OPP table
# in the ARM64 guest, not with the disabled DOE overrides in the phone DT.
opp=work/sources/rely/drivers/misc/mediatek/base/power/cpufreq_v1/src/mach/mt6877
sed -n '1,12p; /^static unsigned int MT6833_B25GTbl\[/,/^};/p; /^static unsigned char CCI_B25GTbl\[/,/^};/p' \
    "$opp/mtk_cpufreq_opp_pv_table.h" | sed -e 's/^static unsigned int MT6833_B25GTbl.*/static const unsigned int b25g_pvt[][4] = {/' \
    -e 's/^static unsigned char CCI_B25GTbl.*/static const unsigned char b25g_cci[][16] = {/' \
    > work/linux/drivers/cpufreq/mt6877-b25g.h
mkdir -p work/include
grep -E '^#define CPU_DVFS_(FREQ|VOLT)[0-9]+_[A-Z0-9]+_B25G[[:space:]]' \
    "$opp/mtk_cpufreq_opp_table.h" > work/include/mt6877-opp.h
python3 ci/energy.py >> work/linux/drivers/cpufreq/mt6877-b25g.h

# Keep the chip-specific ADDA register sequences and interconnect definitions,
# not the 4.14 platform driver, private ALSA headers or ADSP transport.
audio=sound/soc/mediatek/mt6877
mkdir -p "work/linux/$audio"
cp "work/sources/rely/$audio/"{mt6877-reg.h,mt6877-interconnection.h,mt6877-dai-adda.c} "work/linux/$audio/"
sed -i 's/\r$//' "work/linux/$audio/mt6877-dai-adda.c"

# Keep the stock HWC userspace ABI without importing its DRM core or KMS headers.
cp work/sources/rely/include/uapi/drm/mediatek_drm.h work/linux/include/uapi/drm/
apply_patch "$PWD/ci/vkms-hwc.patch"
# ISO support is confined to the guest's dummy_hcd module, never the phone UDC.
apply_patch "$PWD/ci/dummy-iso.patch"

# Never use a board DTS or the complete series from another handset.
shopt -s nullglob
for component in mt6877 android touch display gpu usb nfc haptic tee audio radio; do
    dir="$PWD/port/$component"
    if [[ -e $dir/series ]]; then
        while read -r source number filter; do
            case "$source" in
                ''|'#'*) continue ;;
                ruby) patches=work/sources/ruby/patches/base ;;
                pissarro) patches=work/sources/pissarro/patches ;;
                *) echo "Unknown patch source: $source" >&2; exit 1 ;;
            esac
            files=("$PWD/$patches/$number"-*.patch)
            [[ ${#files[@]} == 1 ]] || { echo "Ambiguous or missing patch $source $number" >&2; exit 1; }
            apply_patch "${files[0]}" ${filter:+"--include=$filter"}
        done < "$dir/series"
    fi
    for patch in "$dir"/*.patch; do apply_patch "$patch"; done
    if [[ -d $dir/linux ]]; then cp -a "$dir/linux/." work/linux/; fi
done
