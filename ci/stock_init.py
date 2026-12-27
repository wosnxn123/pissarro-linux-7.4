# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the stock first-stage init, without a writable disk or firmware redistribution."""
import lzma
import os
from pathlib import Path
import subprocess

from dt_table import check_digest


# OS1.0.24.0.TKTCNXM full OTA boot operations 7..16, each yielding 2 MiB.
# (operation data length, REPLACE_XZ instead of REPLACE, data_sha256_hash)
BOOT_OPS = (
    (2_039_844, True, "cd1e49feff4219f3c5a9380b677cd33293340de0723f723aa99369ee83b397b8"),
    (2_097_152, False, "66351babdc9db86bf738ddcac72ad125f849cfcdfdabb26928fd82316ec90c01"),
    (2_097_152, False, "fd78cc330e897081c1bc99cac90f6f22e9b8583e302861942f4eef2a2397497f"),
    (2_097_152, False, "eee3c14f99cc228089cee83f4cb477c7db668e1c68809be7ec8d078d7d4800c3"),
    (2_084_896, True, "a1e827ebc865387a70ce57e13fdd8856986d981878e152bd6765dd1f1273da5f"),
    (2_089_308, True, "b87f06793028d2ee6253a2f5c1a4c55f9d68441aee58e38041c5a1fc55250629"),
    (2_088_668, True, "631540abf9b189d3d8e485377dd264f5ac914b3cd2def4b0a74c023c64350e6e"),
    (2_088_356, True, "de6d8a8fb7d03924d6c791cd9f1eab3c7a0d2e8276c94fd07d010fb18b0b3b67"),
    (2_089_384, True, "9f8c283afab146ee4b524e64a839ab6281c8998c23a179a071e7955cd273fa1d"),
    (1_343_140, True, "339518eb2db2234d092ef75b8a1a373e49b3d79fe4e93f41314aa9d527106db7"),
)


def fetch_ramdisk(target):
    offset = 16_106_171
    skip = 503_808  # v2 header + padded kernel minus first seven operations
    left = 19_688_691
    chunk = Path("work/boot.op")
    with target.open("wb") as out:
        for i, (size, xz, digest) in enumerate(BOOT_OPS, 7):
            print(f"Verifying original boot operation {i}/16")
            subprocess.run(["curl", "-fsSL", "--max-time", "60", "--retry", "3",
                            "--max-filesize", str(size), "--range", f"{offset}-{offset + size - 1}",
                            "-o", chunk, os.environ["PISSARRO_OTA"]], check=True)
            data = chunk.read_bytes()
            chunk.unlink()
            check_digest(data, digest)
            if xz:
                data = lzma.decompress(data)
            if len(data) != 2 * 1024 * 1024:
                raise ValueError("Unexpected boot operation size")
            left -= out.write(memoryview(data)[skip:skip + left])
            skip = 0
            offset += size
    check_digest(target.read_bytes(), "36d56ac503f7a07d97be5a420b89bd80ebbf3c8da0d59370e14795327797bfe6")


def boot(ramdisk):
    args = ("console=ttyAMA0 ignore_loglevel panic=1 oops=panic bootopt=64S3,32N2,64N2 "
            "buildvariant=user androidboot.hardware=mt6877 androidboot.slot_suffix=_a "
            "androidboot.boot_devices=bootdevice androidboot.force_normal_boot=1")
    cmd = ["timeout", "60", "qemu-system-aarch64", "-machine", "virt,gic-version=3", "-cpu", "max",
           "-smp", "2", "-m", "1536", "-display", "none", "-monitor", "none", "-serial", "stdio",
           "-no-reboot", "-nic", "none", "-device", "virtio-rng-device", "-kernel", "dist/Image-lk.gz",
           "-initrd", ramdisk, "-append", args]
    started = False
    with open("work/logs/stock-init.log", "w") as log, subprocess.Popen(
            cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace") as vm:
        try:
            for line in vm.stdout:
                print(line, end="")
                log.write(line)
                if any(error in line for error in ("Kernel panic", "WARNING: ", "BUG: ", "Oops:",
                                                   "First stage mount skipped", "init: Failed to mount required")):
                    raise RuntimeError("Stock normal boot failed before partition discovery")
                if "init first stage started!" in line:
                    started = True
                marker = "partition(s) not found in /sys, waiting for their uevent(s): "
                if started and marker in line:
                    pending = set(line.split(marker, 1)[1].strip().split(", "))
                    if not {"super", "metadata", "boot_a", "vbmeta_system_a"} <= pending:
                        raise RuntimeError(f"Unexpected first-stage fstab or slot: {pending}")
                    print("Stock init reached the normal first-stage partition wait; stopping before mounts.")
                    return
            raise RuntimeError("Stock init did not reach first-stage partition discovery")
        finally:
            vm.terminate()


if __name__ == "__main__":
    if os.environ.get("GITHUB_ACTIONS") != "true":
        raise SystemExit("Use GitHub Actions")
    ramdisk = Path("work/stock-ramdisk.gz")
    try:
        fetch_ramdisk(ramdisk)
        boot(ramdisk)
    finally:
        ramdisk.unlink(missing_ok=True)
