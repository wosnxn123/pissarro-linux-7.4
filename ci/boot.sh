#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
[[ ${GITHUB_ACTIONS:-} == true ]] || exit 1
word() { od -An -tu8 -j "$2" -N 8 "$1" | tr -d ' '; }
wrap_lk() {
    local image=$1 output=$2 aligned=$3 size bytes
    size=$(word "$image" 16)
    bytes=$(stat -c %s "$image")
    [[ $(od -An -tx4 -j 56 -N 4 "$image" | tr -d ' ') == 644d5241 ]]
    [[ $(word "$image" 8) == 0 && $(( $(word "$image" 24) & 7 )) == 2 ]]
    # Both variants must end below LK's tags_addr in the v2 boot envelope.
    (( size >= bytes && 0x40200000 + size <= 0x47c80000 ))
    aarch64-linux-gnu-gcc -DKERNEL_SIZE="$size" -DKERNEL_IMAGE="\"$image\"" \
        -c port/mt6877/lk-entry.S -o work/lk.o
    aarch64-linux-gnu-ld -Ttext=0 -o work/lk.elf work/lk.o
    aarch64-linux-gnu-objcopy -O binary -j .text work/lk.elf "$aligned"
    cmp -n "$bytes" "$image" "$aligned" 0 $((0x180000))
    gzip -n -c "$aligned" > "$output/Image-lk.gz"

    # Simulate LK's other placement in QEMU by branching to the second
    # entry point. Only the uncompressed VM input gets these two edits.
    printf '\x00\x00\x02\x14' | dd of="$aligned" conv=notrunc status=none
    printf '\x00\x00\x00\x00\x00\x00\x00\x00' | dd of="$aligned" bs=1 seek=8 conv=notrunc status=none
}
wrap_lk work/out/arch/arm64/boot/Image dist work/aligned
wrap_lk work/ram-out/arch/arm64/boot/Image work/ram-only-parts work/ram-aligned

# Use the shared wire layout and independent Rely AP frequency/voltage data.
aarch64-linux-gnu-gcc -Wall -Wextra -Werror -O2 -static -Iwork/include -Iwork/linux/drivers/cpufreq \
    ci/cpufreq.c -o work/cpufreq
for program in init storage schedtune network uidstats freqtimes blkio ram md1; do
    aarch64-linux-gnu-gcc -Wall -Wextra -Werror -O2 -static "ci/$program.c" -o "work/$program"
done
cat > work/md1.list <<EOF
dir /dev 755 0 0
nod /dev/console 600 0 0 c 5 1
dir /sys 755 0 0
file /md1 work/md1 755 0 0
EOF
work/out/scripts/gen_init_cpio work/md1.list > work/md1.cpio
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
file /blkio work/blkio 755 0 0
file /ram work/ram 755 0 0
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

# A drive-less VM with the merged board's dynamic reservation requests.
# Test the four parameters LK appends, at an address reserved only in virt.
python3 ci/ram.py
log=work/logs/warm-ram.log
timeout 60 qemu-system-aarch64 -machine virt,gic-version=3 -cpu "$QEMU_CPU" -m 4096 -smp 2 \
    -nographic -nic none -kernel dist/Image-lk.gz -initrd work/ramfs.cpio -dtb work/ram.dtb \
    -append 'console=ttyAMA0 rdinit=/ram panic=0 oops=panic ramoops.mem_address=0x9df00000 ramoops.mem_size=0x100000 ramoops.pmsg_size=0x40000 ramoops.console_size=0x80000' \
    | tee "$log"
[[ $(grep -cF 'Requesting PSCI warm reset' "$log") == 1 ]]
grep -F 'PASS: private CMA and warm-reset pmsg + console' "$log"
if grep -E 'Kernel panic|WARNING: |BUG: |Oops:|failed to (allocate memory for node|reserve memory for node)' "$log"; then exit 1; fi

# A larger face scenario must be rounded up, not added to SVP. Bad feature
# cells must not convert the placement window into a DMA pool or free it.
for variant in face truncated overflow oversized; do
    cp work/ram.dtb work/ram-variant.dtb
    args='-- invalid'
    # Leave the phone's model in place: neither a string nor a partial
    # compatible match should identify another board as Pissarro MT6877.
    compatible=linux,dummy-virt
    case $variant in
        face) cells=(2d_fr-size 0 20100000); args='cma=16M -- face'; compatible=mediatek,mt6877 ;;
        truncated) cells=(wfd-size 4000000); compatible=xiaomi,pissarro ;;
        overflow) cells=(svp-region-based-size ffffffff ffffffff) ;;
        oversized) cells=(2d_fr-size 0 35000000) ;;
    esac
    fdtput -t s work/ram-variant.dtb / compatible "$compatible"
    fdtput -t x work/ram-variant.dtb /memory-ssmr-features "${cells[@]}"
    log="work/logs/ram-$variant.log"
    timeout 40 qemu-system-aarch64 -machine virt,gic-version=3 -cpu "$QEMU_CPU" -m 4096 -smp 2 \
        -nographic -no-reboot -nic none -kernel dist/Image-lk.gz -initrd work/ramfs.cpio -dtb work/ram-variant.dtb \
        -append "console=ttyAMA0 rdinit=/ram panic=1 oops=panic $args" | tee "$log"
    grep -F 'PASS: alternate SSMR layout' "$log"
    if [[ $variant != face ]]; then
        grep -F '(868352 KiB) map reusable zmc-default' "$log"
    fi
    if grep -E 'Kernel panic|WARNING: |BUG: |Oops:' "$log"; then exit 1; fi
done

truncate -s 256M work/template.raw
mkfs.f2fs -g android -O extra_attr,project_quota,casefold -C utf8 -q -f work/template.raw
qemu-system-aarch64 -machine virt,gic-version=3,dumpdtb=work/smoke.dtb -cpu "$QEMU_CPU" -m 1536 -smp 2 \
    -display none -nic none
# Exercise real cpufreq-dt transitions on two independent clock muxes.
# Only the guest uses PL061 pins 0 and 1. Neither these clocks nor the
# cpufreq-dt module are part of a Xiaomi DT or Android ramdisk.
vm=work/smoke.dtb
pl061=$(fdtget -l "$vm" / | grep -E '^(gpio|pl061)@9030000$')
gpio=$(fdtget -t i "$vm" "/$pl061" phandle)
for cpu in 0 1; do
    low=$((400000000 + cpu * 200000000))
    high=$((2 * low))
    mux=/cpu-mux-$cpu
    opp=/opp-table-$cpu
    base=$((60000 + cpu * 4))
    for rate in "$low" "$high"; do
        clk=/rate-$rate
        fdtput -p -t s "$vm" "$clk" compatible fixed-clock
        fdtput -t i "$vm" "$clk" '#clock-cells' 0
        fdtput -t i "$vm" "$clk" clock-frequency "$rate"
        fdtput -t i "$vm" "$clk" phandle "$((base + (rate == high)))"
        fdtput -p -t i "$vm" "$opp/opp-$rate" opp-hz 0 "$rate"
    done
    fdtput -t s "$vm" "$opp" compatible operating-points-v2
    fdtput -t i "$vm" "$opp" phandle "$((base + 2))"
    fdtput -p -t s "$vm" "$mux" compatible gpio-mux-clock
    fdtput -t i "$vm" "$mux" '#clock-cells' 0
    fdtput -t i "$vm" "$mux" phandle "$((base + 3))"
    fdtput -t i "$vm" "$mux" clocks "$base" "$((base + 1))"
    fdtput -t i "$vm" "$mux" select-gpios "$gpio" "$cpu" 0
    fdtput -t i "$vm" "/cpus/cpu@$cpu" clocks "$((base + 3))"
    fdtput -t i "$vm" "/cpus/cpu@$cpu" operating-points-v2 "$((base + 2))"
done
# Only the guest gets synthetic fixed framebuffer addresses. Include a
# differently owned mblock and a reusable region that must never be mapped.
fdtput -p -t i work/smoke.dtb /reserved-memory '#address-cells' 2
fdtput -t i work/smoke.dtb /reserved-memory '#size-cells' 2
fdtput work/smoke.dtb /reserved-memory ranges
for addr in 70005000 74000000 76000000; do
    node="/reserved-memory/mblock@$addr"
    fdtput -p -t x work/smoke.dtb "$node" reg 0 "$addr" 0 1e00000
    if [[ $addr != 74000000 ]]; then
        fdtput -t s work/smoke.dtb "$node" compatible mediatek,framebuffer
    fi
    if [[ $addr == 76000000 ]]; then
        fdtput work/smoke.dtb "$node" reusable
    fi
done
for kernel in dist/Image-lk.gz work/aligned; do
    log="work/logs/boot-${kernel##*/}.log"
    # Test an LK alarm boot from UFS and a tag truncated after its header.
    tag=(04000000 01000000)
    extra_args=''
    if [[ $kernel == work/aligned ]]; then
        tag+=(07000000 02000000)
        extra_args='androidboot.tee_type=2 CI_UFS=1'
        # Only the partition numbers come from Pissarro. Never use a host
        # block device, phone image or real partition offsets in these tests.
        truncate -s 4M work/lu0.raw
        truncate -s 8M work/lu1.raw
        truncate -s 384M work/lu2.raw
        cat > work/ufs.layout <<'EOF'
label: gpt
unit: sectors
sector-size: 4096

lu2p13: start=256, size=8192, name=metadata
lu2p74: start=16384, size=65536, name=userdata
EOF
        # On Ubuntu 24.04 sfdisk alone converts regular files to 512-byte
        # sectors. Import its script with fdisk's explicit 4 KiB geometry.
        printf 'I\nwork/ufs.layout\nw\n' | fdisk -b 4096 work/lu2.raw
        mke2fs -t ext4 -F -q -b 4096 -E offset=1048576 work/lu2.raw 8192
        dd if=/dev/urandom of=work/ufs.guard bs=4096 count=1 status=none
        for block in 16383 81920; do
            dd if=work/ufs.guard of=work/lu2.raw bs=4096 seek="$block" conv=notrunc status=none
        done
        sha256sum work/lu{0,1}.raw > work/other-lus.sha256
        disks=(-device ufs,id=ufs0,serial=ci)
        for lu in 0 1 2; do
            disks+=(-drive "if=none,id=lu$lu,file=work/lu$lu.raw,format=raw,discard=unmap"
                    -device "ufs-lu,bus=ufs0,drive=lu$lu,lun=$lu")
        done
    else
        truncate -s 32M work/metadata.raw
        mke2fs -t ext4 -F -q -b 4096 work/metadata.raw
        truncate -s 256M work/userdata.raw
        disks=(-drive if=none,id=meta,file=work/metadata.raw,format=raw,discard=unmap -device virtio-blk-device,drive=meta
               -drive if=none,id=data,file=work/userdata.raw,format=raw,discard=unmap -device virtio-blk-device,drive=data)
    fi
    fdtput -p -t x work/smoke.dtb /chosen atag,boot "${tag[@]}"
    timeout 150 qemu-system-aarch64 -machine virt,gic-version=3 -cpu "$QEMU_CPU" -m 1536 -smp 2 \
        -nographic -no-reboot -nic none -kernel "$kernel" -initrd work/ramfs.cpio -dtb work/smoke.dtb \
        -device virtio-rng-device \
        -drive if=none,id=template,file=work/template.raw,format=raw,readonly=on -device virtio-blk-device,drive=template \
        "${disks[@]}" -append "console=ttyAMA0 panic=1 oops=panic binder.debug_mask=0x8007 $extra_args" | tee "$log"
    if [[ $kernel == work/aligned ]]; then
        grep -F 'UFS: LU2 metadata #13 and userdata #74, 4096-byte sectors and BFQ verified' "$log"
        sha256sum -c work/other-lus.sha256
        for block in 16383 81920; do
            cmp -n 4096 work/ufs.guard work/lu2.raw 0 "$((block * 4096))"
        done
        echo 'UFS: LU0, LU1 and both boundaries of userdata preserved'
        # QEMU 8.2 hw/ufs/ufs.c ufs_process_uiccmd lacks DME_GET. A
        # successful I/O test does not exercise physical UniPro negotiation.
        if grep -qF 'Failed getting max supported power mode' "$log"; then
            echo '::notice::QEMU UFS lacks lane negotiation; physical MT6877 power modes remain unverified.'
        fi
    fi
    grep -F 'F2FS /data: v2 inlinecrypt_optimized + fs-verity read back after remount' "$log"
    grep -F 'F2FS /data: CE lock, DE isolation, provisioning reload, casefold, project quota and OTA checkpoint passed' "$log"
    grep -F 'MT6360 TEMP_JC, SC8551A and LN8000 charger samples passed' "$log"
    grep -F 'MT6877 B25G: 48 operating points, CCI maps and firmware request bounds passed' "$log"
    grep -F 'CPU time: two policies, transitions, thread, real UID change, reset and exit passed' "$log"
    grep -F 'MT6360 VBUS, XMUSB350/I350 types, D+/D- routing and unplug precedence passed' "$log"
    grep -F 'MT6359P LK restart markers, recovery alarm mask and TOPRGU boot stages passed' "$log"
    for context in binder hwbinder vndbinder; do
        grep -F "binder_context_manager: context=$context registered=1" "$log"
        grep -F "binder_context_manager: context=$context registered=0" "$log"
    done
    grep -F 'PASS: LK framebuffer ownership and MTK ARM_V7S translations' "$log"
    for bits in 32 64; do
        grep -F "$bits-bit IncFS: deferred read, mapped range, signed reopen and signature rejection passed" "$log"
        grep -F "$bits-bit AOA: events, bulk traffic, teardown and USB audio frames passed" "$log"
    done
    grep -F 'PASS: Pissarro kernel VM smoke' "$log"
    if grep -E 'Kernel panic|WARNING: |BUG: |Oops:' "$log"; then exit 1; fi
done
bash ci/ram-probe.sh
sha256sum -c work/other-lus.sha256
(cd dist && sha256sum Image*.gz *.dtb *.dtbo *.dtb.table kernel.config kernel.release sources > SHA256SUMS)
