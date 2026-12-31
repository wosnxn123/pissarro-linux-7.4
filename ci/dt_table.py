# SPDX-License-Identifier: GPL-2.0-only
"""Single-entry, big-endian DT tables used by the stock Pissarro LK."""
import hashlib
import lzma
import os
from pathlib import Path
import struct


HEADER = struct.Struct(">16I")
FDT = struct.Struct(">II")
PAGE = 2048
STOCK_ARGS = "bootopt=64S3,32N2,64N2 buildvariant=user"
PROBE_ARGS = STOCK_ARGS + " pissarro.ram_only"
PROBE = Path("work/ram-only-parts")


def table_header(size):
    # dt_table_header v0, followed by dt_table_entry { size, offset, id, rev, custom[4] }
    return HEADER.pack(0xD7B7AB1E, HEADER.size + size, 32, 32, 1, 32, PAGE, 0,
                       size, HEADER.size, 0, 0, 0, 0, 0, 0)


def unpack(data):
    size = HEADER.unpack_from(data)[8]
    if data[:HEADER.size] != table_header(size) or HEADER.size + size > len(data):
        raise ValueError("not a Pissarro single-entry DT table")
    if FDT.unpack_from(data, HEADER.size) != (0xD00DFEED, size):
        raise ValueError("DT table does not match its FDT")
    # A signed dtbo partition also has padding and AVB data after the table.
    return data[HEADER.size:HEADER.size + size]


def check_digest(data, expected):
    if hashlib.sha256(data).hexdigest() != expected:
        raise ValueError("OS1.0.24.0.TKTCNXM reference digest mismatch")


def main():
    if os.getenv("GITHUB_ACTIONS") != "true":
        raise SystemExit("Use GitHub Actions")
    # The only REPLACE_XZ operation for dtbo in the official full OTA.
    op = Path("work/stock.dtbo.xz").read_bytes()
    check_digest(op, "52e377e587643ca359bbb0bb46af419324b009bb2f6ab1191b8b9f54d949fbd8")
    stock = lzma.decompress(op)
    check_digest(stock, "c4d90a7a22f818dde7011f00d2e53a91fa8adb3dcc5c3ae13ff808072e59a172")
    Path("work/stock.dtbo").write_bytes(unpack(stock))

    for base in Path("dist").glob("*-base.dtb"):
        fdt = base.read_bytes()
        # Only wrap the unmerged base; LK applies the installed DTBO separately.
        table = base.with_suffix(".dtb.table")
        table.write_bytes(table_header(len(fdt)) + fdt)
        extracted = unpack(table.read_bytes())
        if extracted != fdt:
            raise ValueError(f"{base}: failed DT table round trip")
        (Path("work") / base.name).write_bytes(extracted)

    # Keep the probe pair out of the four stock Android boot choices.
    PROBE.mkdir(exist_ok=True)
    fdt = Path("work/ram-probe-base.dtb").read_bytes()
    table = PROBE / "ram-probe-base.dtb.table"
    table.write_bytes(table_header(len(fdt)) + fdt)
    if unpack(table.read_bytes()) != fdt:
        raise ValueError("RAM probe DT table round trip failed")


if __name__ == "__main__":
    main()
