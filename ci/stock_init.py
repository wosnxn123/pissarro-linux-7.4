# SPDX-License-Identifier: GPL-2.0-only
"""Exercise stock Android 13 init with and without the original system partitions."""
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

from stock_ota import prepare


def boot(root, uri=None):
    # Android writes first-stage diagnostics to /dev/kmsg; the default burst
    # limit loses the actual failure after fsck. These flags are VM-only.
    args = ("console=ttyAMA0 ignore_loglevel printk.devkmsg=on panic=1 oops=panic bootopt=64S3,32N2,64N2 "
            "buildvariant=user androidboot.hardware=mt6877 androidboot.slot_suffix=_a "
            "androidboot.force_normal_boot=1")
    cmd = ["timeout", "600" if uri else "60", "qemu-system-aarch64", "-machine", "virt,gic-version=3",
           "-cpu", "max", "-smp", "2", "-m", "2048", "-display", "none", "-monitor", "none",
           "-serial", "stdio", "-no-reboot", "-nic", "none", "-kernel", "dist/Image-lk.gz",
           "-initrd", root / "ramdisk.gz"]
    if uri:
        cmd += ["-drive", f"file={uri},format=raw,if=none,id=stock",
                "-device", "virtio-blk-device,bus=virtio-mmio-bus.0,drive=stock"]
        args += " tp_printk trace_event=signal:signal_deliver,sched:sched_process_exec"
        args += " androidboot.boot_devices=a000000.virtio_mmio androidboot.veritymode=enforcing " + os.environ["OTA_AVB"]
    else:
        args += " androidboot.boot_devices=bootdevice"
    cmd += ["-device", "virtio-rng-device", "-append", args]
    started = False
    policy = False
    log = Path("work/logs") / ("stock-system.log" if uri else "stock-init.log")
    with log.open("w") as output, subprocess.Popen(
            cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace") as vm:
        try:
            for line in vm.stdout:
                print(line, end="")
                output.write(line)
                if any(error in line for error in ("Kernel panic", "WARNING: ", "BUG: ", "Oops:",
                                                   "First stage mount skipped", "init: Failed to mount required",
                                                   "Failed to verify vbmeta digest", "Top-level vbmeta is disabled",
                                                   "avb_slot_verify failed", "dm-verity device corrupted")):
                    raise RuntimeError("Stock normal boot failed")
                if "init first stage started!" in line:
                    started = True
                if uri:
                    if started and "Loading SELinux policy" in line:
                        policy = True
                    if policy and "init second stage started!" in line:
                        print("Stock Android 13 init reached second stage with the original system images.")
                        return
                else:
                    marker = "partition(s) not found in /sys, waiting for their uevent(s): "
                    if started and marker in line:
                        pending = set(line.split(marker, 1)[1].strip().split(", "))
                        if not {"super", "metadata", "boot_a", "vbmeta_a", "vbmeta_system_a", "vbmeta_vendor_a"} <= pending:
                            raise RuntimeError(f"Unexpected first-stage fstab or slot: {pending}")
                        print("Stock init reached the normal first-stage partition wait without storage.")
                        return
            raise RuntimeError("Stock init did not reach the required boot stage")
        finally:
            vm.terminate()


if __name__ == "__main__":
    if os.environ.get("GITHUB_ACTIONS") != "true":
        raise SystemExit("Use GitHub Actions")
    if len(sys.argv) == 2:
        boot(Path(os.environ["OTA_WORK"]), sys.argv[1])
    else:
        with TemporaryDirectory(dir="work") as tmp:
            root = Path(tmp).resolve()
            os.environ["OTA_WORK"] = str(root)
            os.environ["OTA_AVB"] = prepare(root)
            boot(root)
            subprocess.run(["nbdkit", "-U", "-", "--filter=cow", "python", "ci/ota_nbd.py",
                            "--run", '/usr/bin/python3 -u ci/stock_init.py "$uri"'], check=True)
