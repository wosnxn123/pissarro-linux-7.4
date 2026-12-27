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
aarch64-linux-gnu-gcc -DKERNEL_SIZE="$size" -c port/mt6877/lk-entry.S -o work/lk.o
aarch64-linux-gnu-ld -Ttext=0 -o work/lk.elf work/lk.o
aarch64-linux-gnu-objcopy -O binary -j .text work/lk.elf work/lk
cmp -n "$(stat -c %s "$image")" "$image" work/lk 0 $((0x180000))
gzip -n -c work/lk > dist/Image-lk.gz

# QEMU interprets text_offset, adding 2 MiB when necessary to leave room
# for its firmware. Emulate the other LK entry by loading the *same* code
# at an aligned base and branching directly to the second entry point.
cp work/lk work/aligned
printf '\x00\x00\x02\x14' | dd of=work/aligned conv=notrunc status=none
printf '\x00\x00\x00\x00\x00\x00\x00\x00' | dd of=work/aligned bs=1 seek=8 conv=notrunc status=none

aarch64-linux-gnu-gcc -Wall -Wextra -Werror -O2 -static ci/init.c -o work/init
for arch in aarch64-linux-gnu arm-linux-gnueabihf; do
    "$arch-gcc" -Wall -Wextra -Werror -O2 -static -Iport/android/linux/include/uapi \
        ci/memory.c -o "work/memory-$arch"
done
cat > work/ramfs.list <<EOF
dir /dev 755 0 0
nod /dev/console 600 0 0 c 5 1
dir /adb 755 0 0
dir /selinux 755 0 0
dir /config 755 0 0
file /init work/init 755 0 0
file /memory64 work/memory-aarch64-linux-gnu 755 0 0
file /memory32 work/memory-arm-linux-gnueabihf 755 0 0
EOF
work/out/scripts/gen_init_cpio work/ramfs.list > work/ramfs.cpio
for kernel in dist/Image-lk.gz work/aligned; do
    log="work/logs/boot-${kernel##*/}.log"
    timeout 90 qemu-system-aarch64 -machine virt,gic-version=3 -cpu max -m 1536 -smp 2 \
        -nographic -no-reboot -nic none -kernel "$kernel" -initrd work/ramfs.cpio \
        -append 'console=ttyAMA0 panic=1 oops=panic' | tee "$log"
    grep -F 'PASS: Pissarro kernel VM smoke' "$log"
    if grep -E 'Kernel panic|WARNING: CPU:|BUG: |Oops:' "$log"; then exit 1; fi
done
(cd dist && sha256sum Image*.gz *.dtb *.dtbo kernel.config kernel.release sources > SHA256SUMS)
