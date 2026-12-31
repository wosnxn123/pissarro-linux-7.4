# SPDX-License-Identifier: GPL-2.0-only
"""Check Pissarro boot v2. Only the independently built RAM diagnostic may leave the OTA workspace."""
from mmap import ACCESS_READ, mmap
from pathlib import Path
import subprocess
import sys

from dt_table import PAGE, PROBE_ARGS, STOCK_ARGS, check_digest, unpack
from ram import check_layouts, layout
from unpack_bootimg import unpack_boot_image


def check_boot_images(root, disk, start, partition):
    # Map the actual, unmodified boot_a in the GPT disk. Its AVB footer must
    # never be carried over to a different kernel or different device tree.
    stock = root / "stock"
    size = partition.new_partition_info.size
    with mmap(disk.fileno(), size, access=ACCESS_READ, offset=start) as boot:
        check_digest(boot, partition.new_partition_info.hash.hex())
        original = boot[:PAGE]
        info = unpack_boot_image(boot, stock)
    if (info.boot_magic, info.header_version, info.boot_header_size, info.page_size,
            info.kernel_load_address, info.ramdisk_load_address, info.tags_load_address,
            info.dtb_load_address, info.second_size, info.recovery_dtbo_size) != (
            "ANDROID!", 2, 1660, PAGE, 0x40080000, 0x51100000, 0x47C80000, 0x47C80000, 0, 0):
        raise ValueError("unexpected Pissarro LK boot layout")
    if info.product_name or info.cmdline != STOCK_ARGS or info.extra_cmdline:
        raise ValueError("unexpected Pissarro board name or kernel command line")
    base = stock / "base.dtb"
    base.write_bytes(unpack((stock / "dtb").read_bytes()))
    check_digest((stock / "ramdisk").read_bytes(),
                 "36d56ac503f7a07d97be5a420b89bd80ebbf3c8da0d59370e14795327797bfe6")

    # In particular, do not derive the boot header's OS field from the
    # Android release: the Xiaomi Android 13 OTA still encodes 12.0.0 here.
    args = info.format_mkbootimg_argument()
    kernel = Path("dist/Image-lk.gz")
    args[args.index("--kernel") + 1] = kernel
    payload = root / "unsigned-payload"
    extracted = root / "repacked"
    tables = sorted(Path("dist").glob("*-base.dtb.table"))
    if len(tables) != 4:
        raise ValueError("expected headless, LK-selected and two fixed K16 base tables")
    check_layouts(base, tables)
    headless = layout("dist/pissarro.dtb")
    for source in ("stock", "rely"):
        if layout(f"work/ram-probe-{source}.dtb") != headless:
            raise ValueError(f"RAM probe changed the {source} LK memory layout")
    # Repack the isolated diagnostic pair first. The final unpacked files
    # below must still be the untouched Xiaomi ramdisk for stock_init.py.
    probe = Path("dist/ram-probe")
    for table in [probe / "ram-probe-base.dtb.table", *tables]:
        diagnostic = table.parent == probe
        ramdisk = probe / "initramfs.cpio.gz" if diagnostic else stock / "ramdisk"
        args[args.index("--ramdisk") + 1] = ramdisk
        args[args.index("--dtb") + 1] = table
        cmdline = PROBE_ARGS if diagnostic else STOCK_ARGS
        args[args.index("--cmdline") + 1] = cmdline
        subprocess.run([sys.executable, "work/mkbootimg.py", *args, "--output", payload], check=True)
        used = payload.stat().st_size
        # No AVB footer, original boot padding, vendor ramdisk or appended
        # recovery content may leak into a newly assembled boot payload.
        parts = (("kernel", kernel), ("ramdisk", ramdisk), ("dtb", table))
        expected_size = PAGE + sum((part.stat().st_size + PAGE - 1) & -PAGE for _, part in parts)
        if used != expected_size or used + 65536 > size:
            raise ValueError(f"{table}: incorrect payload size or insufficient space for AVB")
        with payload.open("rb") as image:
            actual = image.read(PAGE)
            # Check each changed field rather than skipping the command
            # line or permitting a stray diagnostic flag on an Android table.
            if actual[64:576] != cmdline.encode("ascii").ljust(512, b"\0"):
                raise ValueError(f"{table}: wrong boot mode")
            for offset, (_, part) in zip((8, 16, 1648), parts):
                if int.from_bytes(actual[offset:offset + 4], "little") != part.stat().st_size:
                    raise ValueError(f"{table}: wrong component size for {part.name}")
            for lo, hi in ((0, 8), (12, 16), (20, 64), (608, 1648), (1652, PAGE)):
                if actual[lo:hi] != original[lo:hi]:
                    raise ValueError(f"{table}: stock header changed inside {lo}:{hi}")
            image.seek(0)
            unpack_boot_image(image, extracted)
        for name, source in parts:
            subprocess.run(["cmp", source, extracted / name], check=True)
        if diagnostic:
            # All three inputs are compiled from source. The signed boot_a
            # and every payload containing Xiaomi's ramdisk stay temporary.
            out = Path("work/ram-only")
            out.mkdir()
            payload.replace(out / "pissarro-7.4-RAM-ONLY-DO-NOT-FLASH.boot-v2")
        print(f"{table.name}: AOSP boot v2 round trip passed ({used} bytes, unsigned)")
    payload.unlink()
