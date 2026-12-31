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



# The Xiaomi boot has its own temporary GPT, UFS LUs and read-only kernel
# inputs. Only the synthetic smoke guests share writable fixture disks.
bash ci/ram-probe.sh
verify() {
    local suite=$1 start=$SECONDS result=passed
    shift
    if ! "$@"; then
        echo "::error::$suite failed"
        result=failed
    fi
    echo "$suite: $result in $((SECONDS - start)) s" | tee -a "$GITHUB_STEP_SUMMARY"
    [[ $result == passed ]]
}
verify 'ARM32/64, LK, M4U, UFS, FBE and RAM isolation' bash ci/smoke.sh &
smoke=$!
verify 'Xiaomi boot v2, AVB, Binder and late-fs' /usr/bin/python3 -u ci/stock_init.py &
stock=$!
# Keep diagnostics from both branches; neither result may mask the other.
failed=0
wait "$smoke" || failed=1
wait "$stock" || failed=1
exit "$failed"
