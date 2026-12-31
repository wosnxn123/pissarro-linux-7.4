# SPDX-License-Identifier: GPL-2.0-only
"""Check the Pissarro boot-v2 envelope in the disposable OTA workspace only."""
from mmap import ACCESS_READ, mmap
from pathlib import Path
import subprocess
import sys

from dt_table import PAGE, check_digest, unpack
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
        subprocess.run([sys.executable, "work/mkbootimg.py", *args, "--output", payload], check=True)
        used = payload.stat().st_size
        if used % PAGE or used + 65536 > size:
            raise ValueError(f"{table}: bad page alignment or insufficient space for AVB")
        with payload.open("rb") as image:
            actual = image.read(PAGE)
            # Only kernel size, component ID, DT table size and (for the
            # diagnostic payload alone) ramdisk size may differ.
            if diagnostic and int.from_bytes(actual[16:20], "little") != ramdisk.stat().st_size:
                raise ValueError("wrong probe ramdisk size")
            for lo, hi in ((0, 8), (12, 16), (20 if diagnostic else 16, 576), (608, 1648), (1652, PAGE)):
                if actual[lo:hi] != original[lo:hi]:
                    raise ValueError(f"{table}: stock header changed inside {lo}:{hi}")
            image.seek(0)
            unpack_boot_image(image, extracted)
        for name, source in (("kernel", kernel), ("ramdisk", ramdisk), ("dtb", table)):
            subprocess.run(["cmp", source, extracted / name], check=True)
        print(f"{table.name}: AOSP boot v2 round trip passed ({used} bytes, unsigned)")
    payload.unlink()
