#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
[[ ${GITHUB_ACTIONS:-} == true ]] || exit 1
mkdir -p work/sources
cd work/sources

download() {
    curl --fail --location --silent --show-error --retry 3 --retry-max-time 180 -o "$2" "$1"
}

fetch() {
    local repo=$1 rev=$2 dir=$3
    shift 3
    echo "$repo $rev" | tee -a revisions
    mkdir "$dir"
    download "https://codeload.github.com/$repo/tar.gz/$rev" "$dir.tar.gz"
    tar -xzf "$dir.tar.gz" --strip-components=1 -C "$dir" "$@"
    rm "$dir.tar.gz"
}

echo 'torvalds/linux 87b69755cfd30f028f8f8822a7f1ea88036f7d88' > revisions
download https://cdn.kernel.org/pub/linux/kernel/v7.x/linux-7.4.tar.gz linux-7.4.tar.gz &
linux_pid=$!
fetch lky005/ruby-linux-mainline c4abe046619f238a47881d6231868e16dc4f7228 ruby
fetch Ac1d1x/pissarro-kernel c15a740ad948bb86dacdbc10ae5d02835bb1e06a pissarro
fetch Benetti-Engineering/mali-bifrost-driver 6900f69f8536afe3153a6ee7a694ab552382b428 bifrost
rely=1b4fa2becee3acde1ced164293f6d996e70af3ce
fetch Rely-xcy/android_kernel_xiaomi_pissarro_rely "$rely" rely --wildcards \
    "android_kernel_xiaomi_pissarro_rely-$rely/arch/arm64/boot/dts/*" \
    "android_kernel_xiaomi_pissarro_rely-$rely/include/*" \
    "android_kernel_xiaomi_pissarro_rely-$rely/sound/soc/mediatek/mt6877/*" \
    "android_kernel_xiaomi_pissarro_rely-$rely/drivers/misc/mediatek/base/power/cpufreq_v1/src/mach/mt6877/mtk_cpufreq_opp*table.h" \
    "android_kernel_xiaomi_pissarro_rely-$rely/drivers/misc/mediatek/teei/400/*" \
    "android_kernel_xiaomi_pissarro_rely-$rely/drivers/misc/mediatek/btif/*" \
    "android_kernel_xiaomi_pissarro_rely-$rely/drivers/misc/mediatek/connectivity/*" \
    "android_kernel_xiaomi_pissarro_rely-$rely/drivers/misc/mediatek/gpu/gpu_mali/mali_valhall/mali-r32p1/drivers/gpu/arm/midgard/include/uapi/gpu/arm/midgard/*" \
    "android_kernel_xiaomi_pissarro_rely-$rely/arch/arm64/configs/pissarro_defconfig"
wait "$linux_pid"
