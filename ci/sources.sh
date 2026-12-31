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
    "android_kernel_xiaomi_pissarro_rely-$rely/drivers/pinctrl/mediatek/pinctrl-mtk-mt6877.h" \
    "android_kernel_xiaomi_pissarro_rely-$rely/drivers/misc/mediatek/base/power/cpufreq_v1/src/mach/mt6877/mtk_cpufreq_opp*table.h" \
    "android_kernel_xiaomi_pissarro_rely-$rely/drivers/misc/mediatek/base/power/include/upower_v2/mtk_unified_power_data_mt6877.h" \
    "android_kernel_xiaomi_pissarro_rely-$rely/drivers/misc/mediatek/teei/400/*" \
    "android_kernel_xiaomi_pissarro_rely-$rely/drivers/misc/mediatek/btif/*" \
    "android_kernel_xiaomi_pissarro_rely-$rely/drivers/misc/mediatek/connectivity/*" \
    "android_kernel_xiaomi_pissarro_rely-$rely/drivers/misc/mediatek/gpu/gpu_mali/mali_valhall/mali-r32p1/drivers/gpu/arm/midgard/include/uapi/gpu/arm/midgard/*" \
    "android_kernel_xiaomi_pissarro_rely-$rely/arch/arm64/configs/pissarro_defconfig"

# The stock vendor enables incremental installation. Fetch only the ACK
# filesystem and its UAPI, not another kernel tree. Hash the uncompressed
# source manifest because Gitiles can regenerate the gzip wrapper.
ack=2b61eb911346e930d0453e4b405b52f6c17df1f1
common=https://android.googlesource.com/kernel/common
echo "android/kernel/common $ack" >> revisions
mkdir -p common/fs/incfs common/include/uapi/linux
download "$common/+archive/$ack/fs/incfs.tar.gz" incfs.tar.gz
tar -xzf incfs.tar.gz -C common/fs/incfs --exclude=OWNERS
download "$common/+/$ack/include/uapi/linux/incrementalfs.h?format=TEXT" incfs.b64
base64 -d incfs.b64 > common/include/uapi/linux/incrementalfs.h
(
    cd common
    export LC_ALL=C
    sha256sum fs/incfs/{Kconfig,Makefile,*.[ch]} include/uapi/linux/incrementalfs.h > ../incfs.sha256
)
echo 'a9e2166c5bbe575710c0f8ef8fbc65761d455f41df655bc71fc077c48e413a74  incfs.sha256' | sha256sum -c -
rm incfs.tar.gz incfs.b64
wait "$linux_pid"
