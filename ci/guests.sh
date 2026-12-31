#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
[[ ${GITHUB_ACTIONS:-} == true ]] || exit 1

# Use the shared wire layout and independent Rely AP frequency/voltage data.
aarch64-linux-gnu-gcc -Wall -Wextra -Werror -O2 -static -Iwork/include -Iwork/linux/drivers/cpufreq \
    ci/cpufreq.c -o work/cpufreq
for program in init storage schedtune network uidstats freqtimes blkio ram md1 suspend; do
    aarch64-linux-gnu-gcc -Wall -Wextra -Werror -O2 -static "ci/$program.c" -o "work/$program"
done
aarch64-linux-gnu-gcc -Wall -Wextra -Werror -O2 -static -s -Ici port/mt6877/ram-probe.c -o work/ram-probe
aarch64-linux-gnu-gcc -Wall -Wextra -Werror -O2 -static ci/probe-host.c -o work/probe-host
cc -Wall -Wextra -Werror -O2 ci/radio.c -o work/radio
rely_gpu=work/sources/rely/drivers/misc/mediatek/gpu/gpu_mali/mali_valhall/mali-r32p1/drivers/gpu/arm/midgard
mkdir -p work/drm-headers/{drm,linux}
cp work/linux/include/uapi/drm/{drm,drm_mode,drm_fourcc,mediatek_drm}.h work/drm-headers/drm/
cp work/linux/include/uapi/linux/{bits,const,sync_file}.h work/drm-headers/linux/
mkdir -p work/include/linux
cp work/linux/include/uapi/linux/{incrementalfs,keyctl}.h work/include/linux/
for arch in aarch64-linux-gnu arm-linux-gnueabihf; do
    "$arch-gcc" -Wall -Wextra -Werror -O2 -static -D__user= -isystem work/include \
        ci/incfs.c -o "work/incfs-$arch"
    "$arch-gcc" -Wall -Wextra -Werror -O2 -static ci/pcm.c -o "work/pcm-$arch"
    "$arch-gcc" -Wall -Wextra -Werror -O2 -static ci/irtx.c -o "work/irtx-$arch"
    "$arch-gcc" -Wall -Wextra -Werror -O2 -static -D__user= -isystem work/drm-headers \
        ci/hwc.c -o "work/hwc-$arch"
    "$arch-gcc" -Wall -Wextra -Werror -O2 -static \
        -isystem work/linux/drivers/misc/mediatek/teei/400/common/include ci/utos.c -o "work/utos-$arch"
    "$arch-gcc" -Wall -Wextra -Werror -O2 -static -Iport/android/linux/include/uapi \
        ci/memory.c -o "work/memory-$arch"
    for program in mtp accessory; do
        "$arch-gcc" -Wall -Wextra -Werror -O2 -static -D__user= -Iport/usb/linux/include/uapi \
            "ci/$program.c" -o "work/$program-$arch"
    done
    "$arch-gcc" -Wall -Wextra -Werror -O2 -DMALI_USE_CSF=0 -DMTK_GPU_BM_2 \
        -Iwork/include -include work/linux/include/linux/kconfig.h \
        -isystem "$rely_gpu/include/uapi/gpu/arm/midgard" -c ci/mali_rely.c -o "work/rely-$arch.o"
    "$arch-gcc" -Wall -Wextra -Werror -O2 -DMALI_USE_CSF=0 -static \
        -isystem work/sources/bifrost/include/uapi/gpu/arm/bifrost \
        ci/mali.c "work/rely-$arch.o" -o "work/mali-$arch"
done
# Sign a two-block file with a short tail and a second, different payload.
# Only public material enters this synthetic guest, never a boot artifact.
(
    cd work
    umask 077
    trap 'rm -f incfs-key.pem' EXIT
    openssl req -x509 -newkey rsa:2048 -noenc -sha256 -days 1 -subj /CN=IncFS-CI \
        -keyout incfs-key.pem -out incfs-cert.pem
    openssl x509 -in incfs-cert.pem -outform der -out incfs-cert.der
    head -c 4213 /dev/urandom > incfs-payload
    fsverity sign incfs-payload incfs.sig --key=incfs-key.pem --cert=incfs-cert.pem
    fsverity sign incfs-cert.der other.sig --key=incfs-key.pem --cert=incfs-cert.pem
)
