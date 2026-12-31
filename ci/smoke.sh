#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
[[ ${GITHUB_ACTIONS:-} == true ]] || exit 1

# 独立无盘来宾：不加载测试模块，不向原版 Android 或手机发送休眠请求。
log=work/logs/suspend.log
timeout 45 qemu-system-aarch64 -machine virt,gic-version=3 -cpu "$QEMU_CPU" -m 1024 -smp 2 \
    -display none -monitor none -serial stdio -no-reboot -nic none \
    -kernel dist/Image-lk.gz -initrd work/ramfs.cpio \
    -append 'console=ttyAMA0 rdinit=/suspend panic=1 oops=panic' | tee "$log"
grep -F 'PASS: wakelock abort, PL031 wake IRQ, Android suspend times and reason reset' "$log"
if grep -E 'Kernel panic|WARNING: |BUG: |Oops:|FAIL:' "$log"; then exit 1; fi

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
# One virtual CPU per domain. Keep the phone's relative per-MHz capacity
# but use two-state virtual OPPs, not hardware registers or voltages.
if fdtget -l "$vm" /cpus | grep -qx cpu-map; then
    fdtput -r "$vm" /cpus/cpu-map
fi
for cpu in 0 1; do
    low=$((400000000 + cpu * 200000000))
    high=$((2 * low))
    mux=/cpu-mux-$cpu
    opp=/opp-table-$cpu
    base=$((60000 + cpu * 4))
    node=/cpus/cpu@$cpu
    if ! handle=$(fdtget -t i "$vm" "$node" phandle 2>/dev/null); then
        handle=$((61000 + cpu))
        fdtput -t i "$vm" "$node" phandle "$handle"
    fi
    fdtput -p -t i "$vm" "/cpus/cpu-map/cluster$cpu/core0" cpu "$handle"
    fdtput -t i "$vm" "$node" capacity-dmips-mhz "$((cpu ? 927 : 269))"
    for rate in "$low" "$high"; do
        clk=/rate-$rate
        fdtput -p -t s "$vm" "$clk" compatible fixed-clock
        fdtput -t i "$vm" "$clk" '#clock-cells' 0
        fdtput -t i "$vm" "$clk" clock-frequency "$rate"
        fdtput -t i "$vm" "$clk" phandle "$((base + (rate == high)))"
        fdtput -p -t i "$vm" "$opp/opp-$rate" opp-hz 0 "$rate"
        if (( cpu == 0 )); then uw=$((rate == low ? 40000 : 100000));
        else uw=$((rate == low ? 300000 : 900000)); fi
        fdtput -t i "$vm" "$opp/opp-$rate" opp-microwatt "$uw"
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
    initrd=work/ramfs.cpio
    if [[ $kernel == work/aligned ]]; then
        # 验证阶段临时生成三把随机测试密钥。仅这两个无网络的合成 UFS
        # 来宾使用，文件在内存盘中且不进入缓存、日志、OTA 或交付物。
        ephemeral=$(mktemp -d /dev/shm/pissarro-ci.XXXXXXXX)
        trap 'rm -f "$ephemeral"/{keys,keys.list,ufs.cpio}; rmdir "$ephemeral"' EXIT
        dd if=/dev/urandom of="$ephemeral/keys" bs=64 count=3 status=none
        printf 'file /ufs-test-keys %s/keys 400 0 0\n' "$ephemeral" > "$ephemeral/keys.list"
        initrd=$ephemeral/ufs.cpio
        cp work/ramfs.cpio "$initrd"
        work/out/scripts/gen_init_cpio "$ephemeral/keys.list" >> "$initrd"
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
        -nographic -no-reboot -nic none -kernel "$kernel" -initrd "$initrd" -dtb work/smoke.dtb \
        -device virtio-rng-device \
        -drive if=none,id=template,file=work/template.raw,format=raw,readonly=on -device virtio-blk-device,drive=template \
        "${disks[@]}" -append "console=ttyAMA0 panic=1 oops=panic binder.debug_mask=0x8007 $extra_args" | tee "$log"
    if [[ $kernel == work/aligned ]]; then
        grep -F 'UFS: LU2 metadata #13 and userdata #74, 4096-byte sectors and BFQ verified' "$log"
        grep -F 'F2FS /data: v2 inlinecrypt_optimized + fs-verity read back after remount' "$log"
        # 换回另一种 LK 入口启动全新虚拟机。只接回三块 LU，不提供文件系统模板。
        cold=work/logs/ufs-cold.log
        timeout 60 qemu-system-aarch64 -machine virt,gic-version=3 -cpu "$QEMU_CPU" -m 1536 -smp 2 \
            -nographic -no-reboot -nic none -kernel dist/Image-lk.gz -initrd "$initrd" -dtb work/smoke.dtb \
            -device virtio-rng-device "${disks[@]}" \
            -append "console=ttyAMA0 panic=1 oops=panic $extra_args CI_REOPEN=1" | tee "$cold"
        grep -F 'UFS cold boot: dm-default-key, DE before CE, encrypted casefold media, project ID and fs-verity passed' "$cold"
        grep -F 'PASS: independent UFS cold boot' "$cold"
        if grep -E 'Kernel panic|WARNING: |BUG: |Oops:|EXT4-fs error|F2FS-fs .*corrupt' "$cold"; then exit 1; fi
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
    grep -F 'B25G energy: both domains, 32 frequency ceilings and per-core microwatts passed' "$log"
    grep -F 'SchedTune: capped worker and background move isolated from boosted parent' "$log"
    grep -F 'EAS: schedutil evaluated both unequal-capacity CPUs for the waking worker' "$log"
    grep -F 'EAS: userspace governor fallback and big-policy ceiling passed' "$log"
    grep -F 'CPU time: two policies, transitions, thread, real UID change, reset and exit passed' "$log"
    grep -F 'MT6360 VBUS, XMUSB350/I350 types, D+/D- routing and unplug precedence passed' "$log"
    grep -F 'MT6359P LK restart markers, recovery alarm mask and TOPRGU boot stages passed' "$log"
    for context in binder hwbinder vndbinder; do
        grep -F "binder_context_manager: context=$context registered=1" "$log"
        grep -F "binder_context_manager: context=$context registered=0" "$log"
    done
    grep -F 'PASS: LK framebuffer ownership and MTK ARM_V7S translations' "$log"
    for bits in 32 64; do
        grep -F "$bits-bit: three HWC planes, VKMS pixel readback and shared buffer retirement passed" "$log"
        grep -F "$bits-bit IncFS: deferred read, mapped range, signed reopen and signature rejection passed" "$log"
        grep -F "$bits-bit AOA: events, bulk traffic, teardown and USB audio frames passed" "$log"
    done
    grep -F 'PASS: Pissarro kernel VM smoke' "$log"
    if grep -E 'Kernel panic|WARNING: |BUG: |Oops:' "$log"; then exit 1; fi
done
python3 ci/ram_probe.py
sha256sum -c work/other-lus.sha256
(cd dist && sha256sum Image*.gz *.dtb *.dtbo *.dtb.table kernel.config kernel.release sources > SHA256SUMS)
