#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
[[ ${GITHUB_ACTIONS:-} == true ]] || exit 1
probe=work/ram-only-parts/initramfs.cpio.gz
aarch64-linux-gnu-gcc -Wall -Wextra -Werror -O2 -static -s -Ici port/mt6877/ram-probe.c -o work/ram-probe
cat >work/ram-probe.list <<'EOF'
dir /dev 755 0 0
nod /dev/console 600 0 0 c 5 1
dir /sys 755 0 0
dir /config 700 0 0
file /init work/ram-probe 700 0 0
EOF
work/out/scripts/gen_init_cpio work/ram-probe.list | gzip -n -c > "$probe"

# Append a separate CI-only archive. Neither the simulated host nor its
# module goes into the diagnostic ramdisk, still less the Android ramdisk.
aarch64-linux-gnu-gcc -Wall -Wextra -Werror -O2 -static ci/probe-host.c -o work/probe-host
for build in out ram-out; do
    cat >work/probe-host.list <<EOF
file /host work/probe-host 700 0 0
file /dummy_hcd.ko work/$build/drivers/usb/gadget/udc/dummy_hcd.ko 600 0 0
EOF
    cp "$probe" "work/$build/probe-vm.gz"
    work/out/scripts/gen_init_cpio work/probe-host.list | gzip -n -c >> "work/$build/probe-vm.gz"
done
python3 ci/ram_probe.py
