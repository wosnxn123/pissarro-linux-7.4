# SPDX-License-Identifier: GPL-2.0-only
"""Verify the packaged PID 1. Never give virt the phone's MMIO or firmware."""
import os
from pathlib import Path
import subprocess

from dt_table import PROBE_ARGS


if os.environ.get("GITHUB_ACTIONS") != "true":
    raise SystemExit("Use GitHub Actions")

base = ["qemu-system-aarch64", "-cpu", os.environ["QEMU_CPU"], "-smp", "2", "-m", "1024",
        "-monitor", "none", "-display", "none", "-nic", "none"]
virt = Path("work/probe-virt.dtb")
profile = Path("work/ram-probe-stock.dtb")
subprocess.run([*base, "-machine", f"virt,gic-version=3,dumpdtb={virt}"], check=True)


def put(node, prop, *args):
    subprocess.run(["fdtput", "-p", "-t", "s", virt, node, prop, *args], check=True)


def boot(label, expected, *, kernel="dist/Image-lk.gz", host=False, disk=False, ufs=False, header=False):
    initrd = "work/probe-vm.gz" if host else "dist/ram-probe/initramfs.cpio.gz"
    cmd = [*base, "-machine", "virt,gic-version=3", "-no-reboot", "-serial", "stdio",
           "-dtb", virt, "-kernel", kernel, "-initrd", initrd, "-append",
           "console=ttyAMA0 panic=1 panic_on_warn=1 oops=panic" + (" " + PROBE_ARGS if header else "") +
           (" rdinit=/host" if host else "")]
    if ufs:
        # A real virtual PCI function is present, but neither probe may
        # enable DMA. Even the wrong-tree test must block UFS before init.
        cmd += ["-device", "ufs,id=ufs0,serial=ci", "-drive",
                "file=work/lu0.raw,if=none,id=lu0,format=raw",
                "-device", "ufs-lu,bus=ufs0,drive=lu0,lun=0"]
    blocked = False
    if disk:
        cmd += ["-drive", "file=work/metadata.raw,if=none,id=guard,format=raw,readonly=on",
                "-device", "virtio-blk-device,drive=guard"]
    found = False
    with (Path("work/logs") / f"probe-{label}.log").open("w") as log, subprocess.Popen(
            ["timeout", "30", *cmd], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            text=True, errors="replace") as vm:
        try:
            for line in vm.stdout:
                log.write(line)
                if any(err in line for err in ("WARNING: ", "Kernel panic", "Oops:", "BUG: ")):
                    raise RuntimeError(line.strip())
                if "Pissarro RAM-only: UFS probe blocked" in line:
                    blocked = True
                if ufs and ("scsi host" in line or "[sda]" in line or
                            ("pissarro-probe: PID 1 entered" in line and not blocked)):
                    raise RuntimeError(f"RAM probe {label}: UFS was not isolated before PID 1: {line}")
                if "pissarro-probe:" in line or "USB host " in line:
                    print(line.strip())
                if expected in line:
                    found = True
                    if not host:
                        break  # refusals deliberately stay in RAM without rebooting
            if ufs and not blocked:
                raise RuntimeError(f"RAM probe {label}: no early UFS refusal")
            if not found or (host and vm.wait()):
                raise RuntimeError(f"RAM probe {label}: missing {expected} or VM failure")
        finally:
            vm.terminate()
    print(f"RAM probe {label}: {expected}")


# fdtput packs the dump before the first boot. A raw QEMU 8.2 dump is
# padded to 1 MiB; reloading it with -dtb allocates 2*(size+10000), larger
# than arm64's 2 MiB FDT limit. Copy only status, never phone MMIO.
ufs = "/ufshci@11270000"
for node in (ufs, "/msdc@11230000", "/msdc@11240000"):
    status = subprocess.check_output(["fdtget", "-t", "s", profile, node, "status"], text=True).strip()
    put(node, "status", status)
# Header alone, then both markers and finally only the DT marker.
boot("wrong-tree", "refused: not the RAM probe tree", ufs=True, header=True)
put("/", "xiaomi,ram-probe")
boot("drive", "refused: block device present", disk=True)
for label, kernel in (("lk", "dist/Image-lk.gz"), ("aligned", "work/aligned")):
    boot(label, "PASS: ACM-only RAM probe, PID 1, two live heartbeats and no echo",
         kernel=kernel, host=True, ufs=True, header=label == "lk")
put(ufs, "status", "okay")
boot("enabled", "refused: controller not disabled")
put(ufs, "status", "disabled")
put(ufs, "compatible", "mediatek,mt6877-ufshci")
boot("matched", "refused: controller still has a driver match")
put("/aliases", "bootdevice", ufs)
boot("alias", "refused: bootdevice alias")
