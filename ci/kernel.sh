#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
[[ ${GITHUB_ACTIONS:-} == true ]] || exit 1
[[ $1 == android || $1 == ram ]] || exit 1
ccache --zero-stats
out="$PWD/work/out"
mkdir -p "$out"
make_kernel() {
    make -j"$(nproc)" -C work/linux O="$out" CC='ccache clang-18' "$@"
}
make_kernel rustavailable
cat port/android.config port/mt6877/mt6877.config port/touch/touch.config port/display/display.config \
    port/usb/usb.config port/gpu/gpu.config port/nfc/nfc.config port/haptic/haptic.config \
    port/tee/tee.config port/audio/audio.config port/radio/radio.config > work/requested.config
# Xiaomi's first-stage ramdisk cannot load our modules. The virtual PCI
# bridge and UFS must probe before /init, just like the phone's MMIO UFS.
# Only virt has a PCI host node; neither driver matches MT6877's controller.
printf '%s\n' CONFIG_USB_DUMMY_HCD=m CONFIG_DRM_VKMS=m CONFIG_SND_ALOOP=m \
    CONFIG_GPIO_PL061=y CONFIG_CPUFREQ_DT=m \
    CONFIG_PCI=y CONFIG_PCI_HOST_GENERIC=y CONFIG_SCSI_UFSHCD_PCI=y >> work/requested.config
make_kernel KCONFIG_ALLCONFIG="$PWD/work/requested.config" alldefconfig
cp "$out/.config" work/logs/kernel.config
# Hidden options and changed Kconfig dependencies can silently drop requested drivers.
grep '^CONFIG_' work/requested.config | sort -u > work/config-wanted
sort "$out/.config" > work/config-actual
comm -23 work/config-wanted work/config-actual | tee work/logs/config-delta
missing=0
for name in ARM64_4K_PAGES ARM64_VA_BITS_39 COMPAT SERIAL_AMBA_PL011_CONSOLE BLK_DEV_INITRD \
    ARCH_MEDIATEK MT6877_BOOTINFO SOC_BUS MT6877_MD1_HANDOFF COMMON_CLK_MT6877 COMMON_CLK_MT6877_IMP_IIC_WRAP PINCTRL_MT6877 MTK_PMIC_WRAP \
    OF_KOBJ OF_RESERVED_MEM CMA DMA_CMA DMABUF_HEAPS_CMA MT6877_ZMC PSTORE_RAM PSTORE_PMSG PSTORE_CONSOLE \
    REGULATOR_MT6359 KEYBOARD_MTK_PMIC KEYBOARD_MT6779 MEDIATEK_WATCHDOG I2C_MT65XX \
    RTC_DRV_MT6397 RTC_DRV_PL031 RTC_HCTOSYS RTC_INTF_DEV RTC_INTF_SYSFS \
    SUSPEND PM_WAKELOCKS ANDROID_WAKEUP_REASONS \
    THERMAL_OF GENERIC_ADC_THERMAL MEDIATEK_MT6577_AUXADC \
    MT6877_LVTS_THERMAL MT6877_PMIC_THERMAL ARM_PSCI_CPUIDLE CPU_IDLE_THERMAL \
    CPU_FREQ_STAT CPU_FREQ_TIMES CPU_FREQ_DEFAULT_GOV_SCHEDUTIL CPU_FREQ_GOV_USERSPACE CPU_FREQ_THERMAL ARM_MT6877_CPUFREQ \
    CPUFREQ_DT_PLATDEV GPIO_PL061 ENERGY_MODEL SCHED_MC SCHED_CLUSTER \
    MFD_MT6360 REGULATOR_MT6360 CHARGER_MT6360 PISSARRO_XMUSB350 TOUCHSCREEN_GOODIX_GT9896 \
    PISSARRO_CHARGER_THERMAL MEDIATEK_MT6360_ADC \
    SCSI_UFS_MEDIATEK SCSI_UFSHCD_PLATFORM SCSI_UFS_CRYPTO RESET_CONTROLLER BLK_DEV_SD PCI PCI_ECAM \
    PCI_HOST_GENERIC PCI_HOST_COMMON SCSI_UFSHCD_PCI \
    EXTCON PHY_MTK_TPHY USB_MTU3_GADGET USB_CONFIGFS_F_FS USB_CONFIGFS_F_MTP USB_F_MTP LEDS_CLASS \
    ANDROID_USB_CONFIGFS_UEVENT USB_CONFIGFS_RNDIS USB_CONFIGFS_ACM USB_CONFIGFS_F_MIDI \
    USB_F_ACC USB_CONFIGFS_F_ACC USB_F_AUDIO_SRC USB_CONFIGFS_F_AUDIO_SRC \
    DRM_MEDIATEK DRM_MEDIATEK_PISSARRO_HWC DRM_PANEL_XIAOMI_K16 PHY_MTK_MIPI_DSI COMMON_CLK_MT6877_MM \
    MALI_BIFROST MALI_REAL_HW COMMON_CLK_MT6877_MFGCFG MTK_SCPSYS_PM_DOMAINS SYNC_FILE \
    NFC_PN553_DEVICES INPUT_AW8697_HAPTIC_K16 MT6877_IRTX \
    MT6877_CONNECTIVITY BT CFG80211 FW_LOADER FW_LOADER_USER_HELPER_FALLBACK PM_SLEEP \
    PM COMMON_CLK_MT6877_AUDSYS SND_SOC_MT6877 SND_SOC_MT6359 SND_SOC_MT6359_ACCDET \
    MEDIATEK_MT6359_AUXADC SND_DYNAMIC_MINORS SND_JACK_INPUT_DEV SND_PCM SND_TIMER SND_PCM_TIMER \
    ZONE_DMA RPMB MICROTRUST_TEE_SUPPORT MICROTRUST_TZ_DRIVER MICROTRUST_VFS_DRIVER \
    MICROTRUST_FP_DRIVER MICROTRUST_KEYMASTER_DRIVER SPI SPI_MASTER SPI_MT65XX MT6877_FINGERPRINT \
    MTK_IOMMU RUST ANDROID_BINDER_IPC_RUST BOOT_CONFIG SECURITY_SELINUX TRACEPOINTS EVENT_TRACING \
    CGROUP_FREEZER ANDROID_FREEZER_MOUNTPOINT \
    SECCOMP BPF_SYSCALL CGROUPS CPUSETS_V1 MEMCG_V1 UCLAMP_TASK_GROUP ANDROID_SCHEDTUNE FS_ENCRYPTION \
    FS_ENCRYPTION_INLINE_CRYPT CRYPTO_AES_ARM64_CE_BLK FS_VERITY DM_VERITY DM_VERITY_FEC DM_DEFAULT_KEY \
    FS_VERITY_BUILTIN_SIGNATURES SYSTEM_DATA_VERIFICATION SYSTEM_TRUSTED_KEYRING KEYS \
    INCREMENTAL_FS LZ4_DECOMPRESS ZSTD_DECOMPRESS FUSE_FS UNICODE QUOTA QFMT_V2 \
    BLK_INLINE_ENCRYPTION_FALLBACK DM_USER EFI_PARTITION EXT4_FS EXT4_FS_SECURITY F2FS_FS EROFS_FS OVERLAY_FS \
    BLK_DEV_THROTTLING MQ_IOSCHED_DEADLINE ZRAM ZRAM_BACKEND_LZ4 SWAP DMA_SHARED_BUFFER \
    IOSCHED_BFQ BFQ_GROUP_IOSCHED ANDROID_BLKIO_BFQ TASK_IO_ACCOUNTING UID_SYS_STATS \
    BATTERY_BQ27XXX BATTERY_BQ27XXX_I2C DMABUF_HEAPS_SYSTEM MTK_ION ASHMEM \
    NETFILTER_XT_MATCH_QUOTA2 NETFILTER_XT_MATCH_QUOTA2_LOG NETFILTER_XT_TARGET_IDLETIMER \
    NETFILTER_XT_TARGET_NFLOG NETFILTER_XT_CONNMARK IP6_NF_MATCH_RPFILTER XFRM_INTERFACE INET_DIAG_DESTROY \
    VIRTIO_MMIO VIRTIO_BLK HW_RANDOM_VIRTIO HW_RANDOM_MTK; do
    if ! grep -qx "CONFIG_$name=y" "$out/.config"; then
        echo "::error::Required built-in missing: $name"
        missing=1
    fi
done
[[ $missing == 0 ]]
grep -qx 'CONFIG_CMA_SIZE_MBYTES=0' "$out/.config"
grep -qx 'CONFIG_USB_DUMMY_HCD=m' "$out/.config"
grep -qx 'CONFIG_DRM_VKMS=m' "$out/.config"
grep -qx 'CONFIG_SND_ALOOP=m' "$out/.config"
grep -qx 'CONFIG_CPUFREQ_DT=m' "$out/.config"
grep -qx 'CONFIG_DRM_GEM_SHMEM_HELPER=m' "$out/.config"
grep -qx '# CONFIG_DEVTMPFS is not set' "$out/.config"
# The RAM-only probe exposes status, not a console or a mass-storage transport.
grep -qx '# CONFIG_U_SERIAL_CONSOLE is not set' "$out/.config"
grep -qx '# CONFIG_MMC is not set' "$out/.config"
grep -qx 'CONFIG_MALI_PLATFORM_NAME="mt6877"' "$out/.config"
grep -qx 'CONFIG_MICROTRUST_TEE_VERSION="400"' "$out/.config"
if grep -qE '^CONFIG_(DRM_PANFROST|MALI_CSF_SUPPORT|MALI_BIFROST_NO_MALI)=' "$out/.config"; then exit 1; fi
if [[ $1 == android ]]; then
    # Compile newly ported drivers before the rest of the tree to surface API drift early.
    echo '::group::Build ported drivers'
    make_kernel -k kernel/sched/core.o kernel/sched/fair.o kernel/cgroup/cgroup.o \
        kernel/power/{main,suspend,wakeup_reason}.o kernel/irq/pm.o drivers/base/power/wakeup.o drivers/mfd/mt6358-irq.o \
        drivers/misc/uid_sys_stats.o drivers/soc/mediatek/mt6877-zmc.o kernel/cred.o kernel/exit.o kernel/fork.o fs/sync.o \
        block/bfq-iosched.o block/bfq-cgroup.o block/bfq-wf2q.o block/elevator.o drivers/block/virtio_blk.o drivers/ufs/core/ufshcd.o \
        drivers/char/hw_random/mtk-rng.o net/netfilter/xt_quota2.o net/netfilter/xt_IDLETIMER.o \
        drivers/block/zram/zram_drv.o drivers/md/dm-default-key.o drivers/md/dm-user.o fs/incfs/ \
        drivers/input/touchscreen/goodix_gt9896.o drivers/input/keyboard/mtk-pmic-keys.o \
        drivers/input/keyboard/mt6779-keypad.o drivers/rtc/rtc-mt6397.o drivers/watchdog/mtk_wdt.o \
        drivers/ufs/host/{ufs-mediatek,ufshcd-pci}.o drivers/of/platform.o drivers/usb/gadget/function/f_mtp.o \
        drivers/usb/gadget/function/f_{accessory,audio_source}.o drivers/usb/gadget/udc/dummy_hcd.o \
        drivers/power/supply/mt6360_charger.o drivers/power/supply/pissarro_xmusb350.o drivers/power/supply/bq27xxx_battery.o \
        drivers/usb/mtu3/ drivers/phy/mediatek/phy-mtk-tphy.o \
        drivers/usb/gadget/udc/core.o drivers/usb/gadget/configfs.o drivers/android/ashmem.o drivers/dma-buf/heaps/ \
        drivers/i2c/busses/i2c-mt65xx.o drivers/soc/mediatek/mtk-pmic-wrap.o drivers/iommu/mtk_iommu.o \
        drivers/soc/mediatek/mt6877-bootinfo.o drivers/soc/mediatek/mt6877-md1.o \
        drivers/iio/adc/mt6577_auxadc.o drivers/thermal/thermal-generic-adc.o drivers/thermal/mediatek/mt6877_{lvts,pmic}.o \
        drivers/iio/adc/mt6360-adc.o drivers/thermal/mediatek/pissarro_charger.o \
        drivers/cpufreq/{mt6877-cpufreq,cpufreq,cpufreq_stats,cpufreq_times,cpufreq-dt}.o \
        kernel/user.o kernel/sched/build_utility.o fs/proc/base.o drivers/thermal/cpufreq_cooling.o \
        drivers/memory/mtk-smi.o drivers/clk/mediatek/ drivers/pinctrl/mediatek/ drivers/pmdomain/mediatek/ \
        drivers/nfc/pn553.o drivers/input/misc/aw8697_k16.o drivers/pwm/mt6877-irtx.o \
        drivers/iio/adc/mt6359-auxadc.o sound/soc/mediatek/ sound/soc/codecs/mt6359.o sound/soc/codecs/mt6359-accdet.o \
        drivers/spi/spi-mt65xx.o drivers/misc/mediatek/teei/400/ drivers/misc/rpmb-core.o drivers/ufs/core/ufs-rpmb.o \
        drivers/misc/mediatek/btif/ drivers/misc/mediatek/connectivity/ \
        drivers/gpu/drm/mediatek/ drivers/gpu/drm/vkms/ drivers/gpu/drm/panel/ drivers/gpu/arm/bifrost/
    echo '::endgroup::'
    echo 'Building the complete ARM64 Image.gz'
    make_kernel Image.gz modules
    for symbol in mtk_wcn_wlan_gen4_init mtk_wcn_wmt_wifi_init mtk_wcn_gpsdl_drv_init mtk_wcn_stpbt_drv_init; do
        grep -E " [Tt] $symbol\$" "$out/System.map"
    done
    for module in scanout energy; do
        make_kernel M="$PWD/ci/$module" MO="$PWD/work/$module" modules
    done
    cp "$out/arch/arm64/boot/Image.gz" dist/
    cp "$out/.config" dist/kernel.config
    cp "$out/include/config/kernel.release" dist/
    grep -E '^7\.4(\.0)?-pissarro$' dist/kernel.release
    bash ci/pack.sh
    inputs=(dist work/ram-probe-base.dtb work/md1.cpio work/ramfs.cpio
            work/out/scripts/gen_init_cpio work/ram-probe work/probe-host work/radio)
else
    # LK supplies *both* bootargs and the final FDT. Even if it replaces both,
    # a diagnostic kernel must not be able to bring up the phone's storage.
    # Use a separate output tree, release and module ABI. Never reconfigure the
    # kernel used by the Xiaomi ramdisk. Keep PCI for the unbound UFS guest test.
    out="$PWD/work/ram-out"
    mkdir -p "$out"
    cp work/out/.config "$out/.config"
    exclude=(SCSI BLK_DEV_SD SCSI_UFSHCD PHY_MTK_UFS MMC MTD BLK_DEV_NVME ATA USB_STORAGE
             RPMB TEE MICROTRUST_TEE_SUPPORT MT6877_FINGERPRINT MT6877_MD1_HANDOFF
             MT6877_CONNECTIVITY ARM_MT6877_CPUFREQ HW_RANDOM_MTK
             ENERGY_MODEL CPU_FREQ_TIMES CPUFREQ_DT CPUFREQ_DT_PLATDEV GPIO_PL061 ANDROID_WAKEUP_REASONS
             MALI_BIFROST DRM SOUND MEDIA_SUPPORT TOUCHSCREEN_GOODIX_GT9896 INPUT_AW8697_HAPTIC_K16
             NFC_PN553_DEVICES MT6877_IRTX ANDROID_BINDER_IPC_RUST RUST
             MD EXT4_FS F2FS_FS EROFS_FS OVERLAY_FS INCREMENTAL_FS
             USB_CONFIGFS_{SERIAL,NCM,RNDIS,MASS_STORAGE,F_MTP,F_ACC,F_FS,F_HID,F_MIDI,F_AUDIO_SRC,F_UAC2})
    opts=()
    for name in "${exclude[@]}"; do opts+=(-d "$name"); done
    work/linux/scripts/config --file "$out/.config" --set-str LOCALVERSION '-pissarro-ram' "${opts[@]}"
    make_kernel olddefconfig
    cp "$out/.config" work/logs/ram-only.config
    for name in "${exclude[@]}" SCSI_UFS_MEDIATEK SCSI_UFSHCD_PCI USB_F_MASS_STORAGE U_SERIAL_CONSOLE; do
        if grep -E "^CONFIG_$name=(y|m)$" "$out/.config"; then
            echo "::error::Forbidden driver in RAM-only kernel: $name"
            exit 1
        fi
    done
    for name in ARM64_4K_PAGES ARCH_MEDIATEK PINCTRL_MT6877 COMMON_CLK_MT6877 MTK_PMIC_WRAP \
        MFD_MT6397 REGULATOR_MT6359 MFD_MT6360 REGULATOR_MT6360 I2C_MT65XX CHARGER_MT6360 \
        MT6877_LVTS_THERMAL MT6877_PMIC_THERMAL PISSARRO_CHARGER_THERMAL MEDIATEK_WATCHDOG \
        PISSARRO_XMUSB350 PHY_MTK_TPHY USB_MTU3_GADGET USB_CONFIGFS_ACM USB_F_ACM OF_KOBJ \
        PCI_HOST_GENERIC VIRTIO_BLK BLK_DEV_INITRD RD_GZIP; do
        grep -qx "CONFIG_$name=y" "$out/.config" || { echo "::error::Missing RAM-only dependency: $name"; exit 1; }
    done
    grep -qx 'CONFIG_USB_DUMMY_HCD=m' "$out/.config"
    make_kernel Image modules
    grep -E '^7\.4(\.0)?-pissarro-ram$' "$out/include/config/kernel.release"
    inputs=()
fi
ccache --show-stats
# Preserve executable bits. No OTA data is fetched before the verification job.
tar -cf "$1.tar" "${inputs[@]}" work/logs "${out#"$PWD/"}"/{arch/arm64/boot/Image,include/config/kernel.release,drivers/usb/gadget/udc/dummy_hcd.ko}
