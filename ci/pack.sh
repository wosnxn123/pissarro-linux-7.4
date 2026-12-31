#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
[[ ${GITHUB_ACTIONS:-} == true ]] || exit 1

cat > work/md1.list <<EOF
dir /dev 755 0 0
nod /dev/console 600 0 0 c 5 1
dir /sys 755 0 0
file /md1 work/md1 755 0 0
EOF
work/out/scripts/gen_init_cpio work/md1.list > work/md1.cpio

cat > work/ramfs.list <<EOF
dir /dev 755 0 0
nod /dev/console 600 0 0 c 5 1
dir /adb 755 0 0
dir /selinux 755 0 0
dir /sys 755 0 0
dir /proc 755 0 0
dir /config 755 0 0
dir /metadata 755 0 0
dir /data 755 0 0
file /storage work/storage 755 0 0
file /incfs64 work/incfs-aarch64-linux-gnu 755 0 0
file /incfs32 work/incfs-arm-linux-gnueabihf 755 0 0
file /incfs-cert.der work/incfs-cert.der 400 0 0
file /incfs-payload work/incfs-payload 400 0 0
file /incfs.sig work/incfs.sig 400 0 0
file /other.sig work/other.sig 400 0 0
file /schedtune work/schedtune 755 0 0
file /cpufreq work/cpufreq 755 0 0
file /uidstats work/uidstats 755 0 0
file /freqtimes work/freqtimes 755 0 0
file /cpufreq-dt.ko work/out/drivers/cpufreq/cpufreq-dt.ko 600 0 0
file /sched_energy.ko work/energy/sched_energy.ko 600 0 0
file /blkio work/blkio 755 0 0
file /ram work/ram 755 0 0
file /suspend work/suspend 755 0 0
file /network work/network 755 0 0
file /dummy_hcd.ko work/out/drivers/usb/gadget/udc/dummy_hcd.ko 600 0 0
file /drm_shmem_helper.ko work/out/drivers/gpu/drm/drm_shmem_helper.ko 600 0 0
file /vkms.ko work/out/drivers/gpu/drm/vkms/vkms.ko 600 0 0
file /lk_scanout.ko work/scanout/lk_scanout.ko 600 0 0
file /snd-aloop.ko work/out/sound/drivers/snd-aloop.ko 600 0 0
file /pcm64 work/pcm-aarch64-linux-gnu 755 0 0
file /pcm32 work/pcm-arm-linux-gnueabihf 755 0 0
file /irtx64 work/irtx-aarch64-linux-gnu 755 0 0
file /irtx32 work/irtx-arm-linux-gnueabihf 755 0 0
file /hwc64 work/hwc-aarch64-linux-gnu 755 0 0
file /hwc32 work/hwc-arm-linux-gnueabihf 755 0 0
file /mtp64 work/mtp-aarch64-linux-gnu 755 0 0
file /mtp32 work/mtp-arm-linux-gnueabihf 755 0 0
file /accessory64 work/accessory-aarch64-linux-gnu 755 0 0
file /accessory32 work/accessory-arm-linux-gnueabihf 755 0 0
file /mali64 work/mali-aarch64-linux-gnu 755 0 0
file /mali32 work/mali-arm-linux-gnueabihf 755 0 0
file /utos64 work/utos-aarch64-linux-gnu 755 0 0
file /utos32 work/utos-arm-linux-gnueabihf 755 0 0
file /init work/init 755 0 0
file /memory64 work/memory-aarch64-linux-gnu 755 0 0
file /memory32 work/memory-arm-linux-gnueabihf 755 0 0
EOF
work/out/scripts/gen_init_cpio work/ramfs.list > work/ramfs.cpio
