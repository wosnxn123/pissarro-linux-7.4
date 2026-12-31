# SPDX-License-Identifier: GPL-2.0-only
"""Read only authenticated ranges of the pinned Xiaomi OTA into a disposable virt disk."""
import bz2
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import json
import lzma
import os
from pathlib import Path
import re
from shutil import copyfileobj
from struct import pack, unpack_from
import subprocess
from threading import get_ident

from dt_table import check_digest
from md1 import check_md1
from stock_boot import check_boot_images
from update_metadata_pb2 import DeltaArchiveManifest


MIB = 1 << 20
UFS_SECTOR = 4096
PAYLOAD = 3868
MANIFEST_SIZE = 233695
LOGICAL = ("system", "vendor", "product", "system_ext", "mi_ext")
PHYSICAL = ("boot", "vbmeta", "vbmeta_system", "vbmeta_vendor")
# /cache points to /data/cache, absent before late-fs. After swapon_all the
# vendor's init.mt6877.rc mounts rescue explicitly under /mnt/rescue instead.
RESCUE_UUID = "87a0cbc4-6670-43e7-aa82-e2f2a31db704"
EARLY_EXT4 = {"protect1": "/mnt/vendor/protect_f", "protect2": "/mnt/vendor/protect_s",
              "nvdata": "/mnt/vendor/nvdata", "nvcfg": "/mnt/vendor/nvcfg", "persist": "/mnt/vendor/persist"}
# Root labels from the pinned ramdisk's plat_file_contexts and vendor_file_contexts.
# The boot HAL visits /metadata before init can restore labels on a newly made fs.
EXT4_TYPES = {"metadata": "metadata_file", "rescue": "cache_file", "protect1": "protect_f_data_file",
              "protect2": "protect_s_data_file", "nvdata": "nvdata_file", "nvcfg": "nvcfg_file",
              "persist": "persist_data_file"}


def fetch(start, length, digest):
    # --output lets curl discard partial data before a transient HTTP retry.
    tmp = Path(os.environ["OTA_WORK"]) / f"range-{get_ident()}"
    subprocess.run(["curl", "-fsSL", "--max-time", "60", "--retry", "3", "--max-filesize",
                    str(length), "--range", f"{start}-{start + length - 1}", "-o", tmp,
                    os.environ["PISSARRO_OTA"]], check=True)
    data = tmp.read_bytes()
    check_digest(data, digest)
    return data


def partitions():
    raw = fetch(PAYLOAD, MANIFEST_SIZE,
                "f730cfe6a42882c053476ff1aec5b1997fd91a2769fef3c93621e4b5351e24bd")
    magic, version, length, signature = unpack_from(">4sQQI", raw)
    if (magic, version, 24 + length + signature) != (b"CrAU", 2, len(raw)):
        raise ValueError("unexpected full OTA metadata")
    manifest = DeltaArchiveManifest()
    manifest.ParseFromString(raw[24:24 + length])
    if manifest.block_size != 4096:
        raise ValueError("unexpected OTA block size")
    return {p.partition_name: p for p in manifest.partitions}


def chunk(start, length, digest, kind, size):
    data = fetch(start, length, digest)
    if kind == 8:
        data = lzma.decompress(data)
    elif kind == 1:
        data = bz2.decompress(data)
    elif kind != 0:
        raise ValueError(f"not a full replacement: {kind}")
    if len(data) != size:
        raise ValueError("OTA extent length mismatch")
    return data


def materialize(fd, start, spec):
    # Each manifest extent is disjoint. Never race on the shared file offset.
    data = chunk(*spec)
    if os.pwrite(fd, data, start) != len(data):
        raise OSError("short write to OTA cache")


def align(size):
    return (size + MIB - 1) & -MIB


def with_checksum(data, pos):
    return data[:pos] + sha256(data).digest() + data[pos + 32:]


def super_metadata(offsets, sizes, total):
    # Android 13 fs_mgr/liblp/metadata_format.h. Two geometry copies, three
    # virtual A/B slots and their backups. Source extents are in 512-byte sectors.
    capacity, slots = 65536, 3
    geometry = with_checksum(pack("<II32xIII", 0x616C4467, 52, capacity, slots, 4096), 8)
    groups = [pack("<36sIQ", b"default", 0, 0)]
    devices = [pack("<QIIQ36sI", MIB // 512, MIB, 0, total, b"super", 0)]
    entries = []
    extents = []
    for i, name in enumerate(LOGICAL):
        entries.append(pack("<36sIIII", (name + "_a").encode(), 1, i, 1, 0))
        extents.append(pack("<QIQI", sizes[name] // 512, 0, offsets[name] // 512, 0))
    tables = b""
    descriptors = b""
    for rows in (entries, extents, groups, devices):
        descriptors += pack("<III", len(tables), len(rows), len(rows[0]))
        tables += b"".join(rows)
    header = pack("<IHHI32xI32s", 0x414C5030, 10, 2, 256, len(tables), sha256(tables).digest())
    header += descriptors + pack("<I124x", 1)
    slot = (with_checksum(header, 12) + tables).ljust(capacity, b"\0")
    return bytes(4096) + geometry.ljust(4096, b"\0") * 2 + slot * (slots * 2)


def blank_ext4(root, disk, name, size):
    # Label synthetic volumes offline, never the OTA or a host filesystem.
    image = root / "empty.ext4"
    label = f"u:object_r:{EXT4_TYPES[name]}:s0\0".encode()
    (root / "context").write_bytes(label)
    uid = RESCUE_UUID if name == "rescue" else "random"
    subprocess.run(["mke2fs", "-q", "-F", "-t", "ext4", "-b", "4096", "-U", uid, image,
                    str(size // 4096)], check=True)
    subprocess.run(["debugfs", "-w", "-R", "ea_set -f context / security.selinux", image],
                   cwd=root, check=True)
    actual = subprocess.check_output(["debugfs", "-R", "ea_get -V / security.selinux", image])
    if actual != label + b"\n" or image.stat().st_size != size:
        raise ValueError(f"invalid synthetic ext4 volume {name}")
    with image.open("rb") as source:
        copyfileobj(source, disk, MIB)
    image.unlink()


def check_ufs_fstab(disk, vendor):
    # 同一 OTA 还带有 eMMC 版 fstab，不能拿它的普通 v2 策略测试 UFS。
    disk.seek(vendor + 17628 * UFS_SECTOR)
    block = disk.read(UFS_SECTOR)
    if not block.startswith(b'# 1 "vendor/mediatek/proprietary/hardware/fstab/mt6877/fstab.in.mt6877"'):
        raise ValueError("unexpected UFS fstab extent")
    entries = [line.split() for line in block.splitlines() if line.startswith(b"/dev/block/by-name/userdata ")]
    options = re.search(rb'^#define DATA_OPTIONS "([^"]+)"$', Path("ci/storage.c").read_bytes(), re.M)
    if not options or entries != [[b"/dev/block/by-name/userdata", b"/data", b"f2fs",
                                   b"noatime,nosuid,nodev," + options[1],
                                   b"wait,check,formattable,quota,reservedsize=128m,latemount,resize,checkpoint=fs,"
                                   b"fileencryption=aes-256-xts:aes-256-cts:v2+inlinecrypt_optimized,"
                                   b"keydirectory=/metadata/vold/metadata_encryption,fsverity"]]:
        raise ValueError("synthetic userdata test does not match the Xiaomi UFS fstab")
    print("Xiaomi UFS fstab: F2FS options, v2+inlinecrypt_optimized, checkpoint and fsverity verified")


def check_radio(disk, vendor):
    # Only copy allocated extents of pinned vendor inodes 2577 and 2576.
    # MCU logical blocks [13, 32) and [34, EOF) are holes; physical block
    # 180207 already belongs to the Wi-Fi MCU, not the last 2358 MCU bytes.
    mcu_size = 141622
    images = bytearray(mcu_size + 2912076)
    view = memoryview(images)
    for block, target in ((180192, view[:13 * 4096]),
                          (180205, view[32 * 4096:34 * 4096]),
                          (179481, view[mcu_size:])):
        disk.seek(vendor + block * 4096)
        if disk.readinto(target) != len(target):
            raise ValueError(f"short vendor firmware extent at block {block}")
    subprocess.run(["work/radio"], input=images, check=True)
    disk.seek(vendor + 178223 * 4096)
    clock = disk.read(17)
    disk.seek(vendor + 180207 * 4096 + 24)
    if clock != b"co_clock_flag=1\n\n" or disk.read(4) != pack("<I", 0xf0380000):
        raise ValueError("unexpected Xiaomi oscillator config or Wi-Fi firmware boundary")


def prepare(root):
    parts = partitions()
    # Authenticate just the operation containing the end of md1rom. Never
    # attach the modem partition to a guest or put it in the build artifacts.
    tail = parts["md1img"].operations[15]
    extent, = tail.dst_extents
    if (extent.start_block, extent.num_blocks) != (7680, 512):
        raise ValueError("unexpected MD1 image extent")
    md1_tail = chunk(PAYLOAD + MANIFEST_SIZE + tail.data_offset, tail.data_length,
                     tail.data_sha256_hash.hex(), tail.type, extent.num_blocks * 4096)
    sizes = {p: parts[p].new_partition_info.size for p in LOGICAL + PHYSICAL}
    relative = {}
    total = MIB
    for p in LOGICAL:
        relative[p] = total
        total += align(sizes[p])

    # A separate GPT disk, not an image for the handset. Only metadata is writable
    # during Android first stage, and all guest writes go to nbdkit's COW layer.
    # libavb reads AVB_VBMETA_MAX_SIZE (64 KiB) from each standalone
    # vbmeta block device. The OTA only writes the first 4 KiB. Leave the
    # rest zero-filled; never extend boot, whose AVB footer is end-relative.
    layout = {p + "_a": max(sizes[p], 65536) if p.startswith("vbmeta") else sizes[p]
              for p in PHYSICAL}
    layout.update(misc=4 * MIB, para=4 * MIB, super=total, userdata=512 * MIB)
    layout.update(dict.fromkeys(EXT4_TYPES, 32 * MIB))
    # Match the handset's first-stage and late-fs GPT indices. All physical
    # offsets and the disposable userdata capacity are VM-only.
    numbers = {"metadata": 13, "boot_a": 32, "super": 61, "userdata": 74}
    free = (n for n in range(1, 129) if n not in numbers.values())
    for name in layout:
        if name not in numbers:
            numbers[name] = next(free)
    # Only GPT LBAs use the hardware sector size. The super metadata above
    # and all device-mapper table extents remain in units of 512 bytes.
    table = f"label: gpt\nunit: sectors\nsector-size: {UFS_SECTOR}\n\n"
    start = MIB
    gpt = {}
    for name in sorted(layout, key=numbers.__getitem__):
        size = layout[name]
        if size % UFS_SECTOR:
            raise ValueError(f"unaligned UFS extent: {name}")
        gpt[name] = start
        table += f"sdc{numbers[name]}: start={start // UFS_SECTOR}, size={size // UFS_SECTOR}, name={name}\n"
        start += align(size)
    path = root / "disk"
    script = root / "lu2.layout"
    script.write_text(table)
    with path.open("w+b", buffering=0) as disk:
        disk.truncate(start + MIB)
        # sfdisk in Ubuntu 24.04 assumes 512-byte sectors for regular files.
        subprocess.run(["fdisk", "-b", str(UFS_SECTOR), path], input=f"I\n{script}\nw\n",
                       text=True, check=True)
        disk.seek(UFS_SECTOR)
        if disk.read(8) != b"EFI PART":
            raise ValueError("missing 4 KiB GPT on the virtual UFS user LU")
        for name in EXT4_TYPES:
            disk.seek(gpt[name])
            blank_ext4(root, disk, name, layout[name])
        # Nonblank opaque bytes exercise mountFstab, not the wiped-device
        # format path. This is neither handset data nor a decryptable volume.
        disk.seek(gpt["userdata"])
        disk.write(os.urandom(2 * UFS_SECTOR))
        disk.seek(gpt["super"])
        disk.write(super_metadata(relative, sizes, total))
        # Hints are just decimal offsets from a previous successful boot, not
        # URLs, digests or disk destinations. Only the signed-off manifest can
        # select a range. Unknown offsets are ignored; misses stay demand-paged.
        plan = root.parent / "ota-readset"
        hints = set(plan.read_text().splitlines()[:512]) if plan.exists() else set()
        prefetch = []
        deferred = []
        for name in PHYSICAL + LOGICAL:
            base = gpt["super"] + relative[name] if name in LOGICAL else gpt[name + "_a"]
            position = 0
            previous = None
            data = None
            for op in parts[name].operations:
                extent, = op.dst_extents
                if extent.start_block * 4096 != position:
                    raise ValueError(f"non-contiguous replacement in {name}")
                spec = (PAYLOAD + MANIFEST_SIZE + op.data_offset, op.data_length,
                        op.data_sha256_hash.hex(), op.type, extent.num_blocks * 4096)
                if name in PHYSICAL:
                    # The boot partition contains many identical compressed padding blocks.
                    if data is None or previous != spec[1:]:
                        data = chunk(*spec)
                        previous = spec[1:]
                    disk.seek(base + position)
                    disk.write(data)
                elif (name == "vendor" and extent.start_block // 512 in (34, 348, 350, 351)) or str(spec[0]) in hints:
                    prefetch.append((base + position, spec))
                else:
                    deferred.append((base + position, spec))
                position += spec[-1]
            if position != sizes[name]:
                raise ValueError(f"incomplete OTA partition {name}")
        (root / "deferred.json").write_text(json.dumps(deferred))
        print(f"OTA: {len(prefetch)} verified-range requests including radio, {len(deferred)} on demand")
        with ThreadPoolExecutor(max_workers=4) as pool:
            pending = [pool.submit(materialize, disk.fileno(), offset, spec) for offset, spec in prefetch]
            check_md1(root, md1_tail)
            for request in pending:
                request.result()
        check_ufs_fstab(disk, gpt["super"] + relative["vendor"])
        check_radio(disk, gpt["super"] + relative["vendor"])
        check_boot_images(root, disk, gpt["boot_a"], parts["boot"])

        # Preserve the OEM chain order in the parent descriptor, including
        # the boot subimage. No disable-verity, permissive or unlock arguments.
        disk.seek(gpt["boot_a"] + sizes["boot"] - 64)
        footer, boot_offset, boot_size = unpack_from(">4s16xQQ", disk.read(64))
        if footer != b"AVBf":
            raise ValueError("missing boot AVB footer")
        chain = b""
        for name in ("vbmeta", "boot", "vbmeta_system", "vbmeta_vendor"):
            disk.seek(gpt[name + "_a"] + (boot_offset if name == "boot" else 0))
            data = disk.read(boot_size if name == "boot" else sizes[name])
            auth, aux = unpack_from(">QQ", data, 12)
            if data[:4] != b"AVB0" or unpack_from(">I", data, 120)[0]:
                raise ValueError(f"invalid AVB chain: {name}")
            chain += data[:256 + auth + aux]
        digest = "ee8a474b907c6e598b4973a9f4575204fcb7b1f0cecfa88939860e5805d6990a"
        check_digest(chain, digest)
        return f"androidboot.vbmeta.size={len(chain)} androidboot.vbmeta.hash_alg=sha256 androidboot.vbmeta.digest={digest}"
