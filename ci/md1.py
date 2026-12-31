# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the LK metadata reader with the Xiaomi MD1 v6 header, not firmware code."""
import os
from struct import pack, unpack_from
import subprocess

from dt_table import PROBE, check_digest


# The mblocks are local to virt. The only bytes taken from the modem image
# are its non-executable 512-byte CHECK_HEADER, already covered by OTA hashes.
TAGS = 0x7FFF0000
MD = 0x80000000
SHARED = 0xA0000000


def tag_area(header, case):
    size, raw = unpack_from("<II", header, 172)
    if case == "short bank":
        size -= 4096
    if case == "wrong chip":
        header = header[:24] + b"MT6853" + header[30:]
    cap = {"no C2K": 13, "unknown type": 15, "type mismatch": 13}.get(case, 14)
    if case in ("no C2K", "unknown type"):
        header = header[:20] + pack("<I", cap) + header[24:]
    records = [(b"hdr_count", pack("<I", 0 if case == "empty table" else 1)),
               (b"hdr_tbl_inf", pack("<QIBbBB8x", MD, size, int(case == "bad ID"),
                                     -33 if case == "table error" else 0, cap, 6)),
               (b"md1_chk", header), (b"md1img", pack("<I", raw)),
               (b"smem_layout", pack("<QII16xI4x", SHARED, 0, 0x800000, 0x800000))]
    if case == "duplicate":
        records.append(records[2])
    if case in ("opt out", "opt in", "negative option", "no option", "short option", "ignore option"):
        records.append((b"opt_using_lk_val", pack("<i", -1 if case == "ignore option" else 1)))
        if case != "no option":
            value = {"opt in": 25, "negative option": -1}.get(case, 0)
            records.append((b"opt_md1_support", pack("<i", value)[:2 if case == "short option" else 4]))
    data = bytearray()
    for name, payload in records:
        start = len(data) + 76
        end = start + len(payload)
        data += pack("<64sIII", name, start, len(payload), end) + payload
    if case == "loop":
        data[72:76] = pack("<I", 0)
    if case == "overflow":
        data[64:68] = pack("<I", 0xFFFFFFFE)
    return data, len(records)


def check_md1(root, tail):
    # The compressed md1rom ends 1,418,336 bytes into OTA operation 15.
    header = tail[1417824:1418336]
    check_digest(header, "dbadeb3d5bb0481a19babe126464bee034d7a658fdad106613676363b01c7cc4")
    if unpack_from("<I", header, 20)[0] != 14 or unpack_from("<II", header, 172) != (467 << 20, 39366748):
        raise ValueError("unexpected MD1 memory requirements")
    dtb, area = root / "md1.dtb", root / "tags"
    base = ["qemu-system-aarch64", "-cpu", os.environ["QEMU_CPU"], "-m", "2048",
            "-display", "none", "-nic", "none", "-monitor", "none"]
    subprocess.run([*base, "-machine", f"virt,gic-version=3,dumpdtb={dtb}"], check=True)

    def put(path, key, *args, fmt="x"):
        subprocess.run(["fdtput", "-p", "-t", fmt, dtb, path, key, *args], check=True)

    put("/reserved-memory", "#address-cells", "2")
    put("/reserved-memory", "#size-cells", "2")
    put("/reserved-memory", "ranges")
    for i, (name, addr, size) in enumerate((("ccci_tag_mem", TAGS, 65536),
                                            ("md1rom", MD, 467 << 20),
                                            ("ap_md_nc_smem", SHARED, 8 << 20))):
        node = f"/reserved-memory/mblock-{i}-{name}"
        put(node, "compatible", f"mediatek,{name}", fmt="s")
        put(node, "reg", "0", f"{addr:x}", "0", f"{size:x}")
        if addr != TAGS:
            put(node, "no-map")

    for case, status in (("absent", None), ("valid v3", 1), ("valid v2", 1), ("loop", 9),
                         ("overflow", 9), ("duplicate", 9), ("short bank", 9), ("wrong chip", 9),
                         ("image error", 5), ("disabled", 0), ("oversize", 33), ("bad ID", 3),
                         ("table error", 5), ("empty table", 5), ("unknown type", 9), ("no C2K", 1),
                         ("type mismatch", 9), ("opt out", 17), ("negative option", 17), ("opt in", 1),
                         ("ignore option", 1), ("no option", 1), ("short option", 1),
                         ("RAM only", None), ("unmarked diagnostic", None), ("wrong owner", 9)):
        data, count = tag_area(header, case)
        area.write_bytes(data)
        if case == "wrong owner":
            put("/reserved-memory/mblock-0-ccci_tag_mem", "compatible", "mediatek,framebuffer", fmt="s")
        if case != "absent":
            info = pack("<QIiIIIi16x", 0 if case == "disabled" else TAGS,
                        65537 if case == "oversize" else len(data), 0,
                        2 if case == "valid v2" else 3, count, 1, -1 if case == "image error" else 0)
            if case == "valid v2":
                info = info[:44]
            put("/chosen", "ccci,modem_info_v2", *(f"{x:x}" for x in info), fmt="bx")
        result = "absent" if status is None else f"{status:08x}"
        cap = 13 if case == "no C2K" else 14 if status in (1, 17) else 0
        extra = "pissarro.ram_only " if case == "RAM only" else ""
        kernel = PROBE / "Image-lk.gz" if case == "unmarked diagnostic" else "dist/Image-lk.gz"
        cmd = [*base, "-machine", "virt,gic-version=3", "-serial", "stdio", "-no-reboot",
               "-dtb", dtb, "-kernel", kernel, "-initrd", "work/md1.cpio",
               "-device", f"loader,file={area},addr={TAGS:#x},force-raw=on",
               "-append", f"console=ttyAMA0 panic=1 panic_on_warn=1 oops=panic {extra}rdinit=/md1 -- {result} {cap}"]
        log = subprocess.check_output(cmd, timeout=25, text=True, errors="replace")
        if f"PASS: LK MD1 status {result}" not in log or any(s in log for s in ("WARNING:", "BUG:", "Oops:")):
            print(log)
            raise RuntimeError(f"MD1 handoff: {case}")
        print(f"MD1 handoff: {case}: {result}, CCCI image capability {cap}")
