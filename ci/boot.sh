#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
[[ ${GITHUB_ACTIONS:-} == true ]] || exit 1
image=work/out/arch/arm64/boot/Image
word() { od -An -tu8 -j "$2" -N 8 "$1" | tr -d ' '; }
size=$(word "$image" 16)
[[ $(od -An -tx4 -j 56 -N 4 "$image" | tr -d ' ') == 644d5241 ]]
[[ $(word "$image" 8) == 0 && $(( $(word "$image" 24) & 7 )) == 2 ]]
(( size >= $(stat -c %s "$image") ))
# LK passes the device tree at tags_addr on the v2 Pissarro boot image.
(( 0x40200000 + size <= 0x47c80000 ))
aarch64-linux-gnu-gcc -DKERNEL_SIZE="$size" -c port/mt6877/lk-entry.S -o work/lk.o
aarch64-linux-gnu-ld -Ttext=0 -o work/lk.elf work/lk.o
aarch64-linux-gnu-objcopy -O binary -j .text work/lk.elf work/lk
cmp -n "$(stat -c %s "$image")" "$image" work/lk 0 $((0x180000))
gzip -n -c work/lk > dist/Image-lk.gz
# Preserve space for the reference ramdisk, v2 header, padding and AVB footer.
page_align() { echo $(( ($1 + 2047) / 2048 * 2048 )); }
for table in dist/*.dtb.table; do
    used=$((2048 + $(page_align "$(stat -c %s dist/Image-lk.gz)") + $(page_align 19688691) + $(page_align "$(stat -c %s "$table")")))
    (( used + 65536 <= 134217728 ))
    echo "$table: v2 payload with reference ramdisk fits boot partition ($used bytes)"
done

# QEMU interprets text_offset, adding 2 MiB when necessary to leave room
# for its firmware. Emulate the other LK entry by loading the *same* code
# at an aligned base and branching directly to the second entry point.
cp work/lk work/aligned
printf '\x00\x00\x02\x14' | dd of=work/aligned conv=notrunc status=none
printf '\x00\x00\x00\x00\x00\x00\x00\x00' | dd of=work/aligned bs=1 seek=8 conv=notrunc status=none

for program in init storage schedtune; do
    aarch64-linux-gnu-gcc -Wall -Wextra -Werror -O2 -static "ci/$program.c" -o "work/$program"
done
for arch in aarch64-linux-gnu arm-linux-gnueabihf; do
    "$arch-gcc" -Wall -Wextra -Werror -O2 -static -Iport/android/linux/include/uapi \
        ci/memory.c -o "work/memory-$arch"
    "$arch-gcc" -Wall -Wextra -Werror -O2 -static -D__user= -Iport/usb/linux/include/uapi \
        ci/mtp.c -o "work/mtp-$arch"
done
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
file /schedtune work/schedtune 755 0 0
file /dummy_hcd.ko work/out/drivers/usb/gadget/udc/dummy_hcd.ko 600 0 0
file /mtp64 work/mtp-aarch64-linux-gnu 755 0 0
file /mtp32 work/mtp-arm-linux-gnueabihf 755 0 0
file /init work/init 755 0 0
file /memory64 work/memory-aarch64-linux-gnu 755 0 0
file /memory32 work/memory-arm-linux-gnueabihf 755 0 0
EOF
work/out/scripts/gen_init_cpio work/ramfs.list > work/ramfs.cpio
truncate -s 256M work/template.raw
mkfs.f2fs -g android -q -f work/template.raw
for kernel in dist/Image-lk.gz work/aligned; do
    log="work/logs/boot-${kernel##*/}.log"
    truncate -s 32M work/metadata.raw
    mke2fs -t ext4 -F -q -b 4096 work/metadata.raw
    truncate -s 0 work/userdata.raw
    truncate -s 256M work/userdata.raw
    timeout 150 qemu-system-aarch64 -machine virt,gic-version=3 -cpu max -m 1536 -smp 2 \
        -nographic -no-reboot -nic none -kernel "$kernel" -initrd work/ramfs.cpio \
        -device virtio-rng-device \
        -drive if=none,id=meta,file=work/metadata.raw,format=raw,discard=unmap -device virtio-blk-device,drive=meta \
        -drive if=none,id=template,file=work/template.raw,format=raw,readonly=on -device virtio-blk-device,drive=template \
        -drive if=none,id=data,file=work/userdata.raw,format=raw,discard=unmap -device virtio-blk-device,drive=data \
        -append 'console=ttyAMA0 panic=1 oops=panic trace_event=rust_binder:binder_context_manager tp_printk' | tee "$log"
    for context in binder hwbinder vndbinder; do
        grep -F "binder_context_manager: context=$context registered=1" "$log"
        grep -F "binder_context_manager: context=$context registered=0" "$log"
    done
    grep -F 'PASS: Pissarro kernel VM smoke' "$log"
    if grep -E 'Kernel panic|WARNING: |BUG: |Oops:' "$log"; then exit 1; fi
done
(cd dist && sha256sum Image*.gz *.dtb *.dtbo *.dtb.table kernel.config kernel.release sources > SHA256SUMS)
