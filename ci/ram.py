# SPDX-License-Identifier: GPL-2.0-only
"""Compare the shipping reservations and exercise only their RAM layout on virt."""
import os
from pathlib import Path
import subprocess


RESERVED = "/reserved-memory"
ZMC = RESERVED + "/zmc-default"


def layout(dtb):
    def fdtget(*args):
        return subprocess.check_output(["fdtget", *args], text=True).splitlines()

    nodes = [RESERVED, "/memory-ssmr-features"]
    nodes.extend(f"{RESERVED}/{name}" for name in fdtget("-l", dtb, RESERVED))
    keys = [(node, prop) for node in nodes for prop in fdtget("-p", dtb, node)
            if prop not in ("phandle", "linux,phandle")]
    # Read raw bytes, including empty properties. Phandle numbers differ between builds.
    values = fdtget("-t", "bx", dtb, *(arg for key in keys for arg in key))
    return dict(zip(keys, values, strict=True))


def check_layouts(stock, tables):
    expected = layout(stock)
    expected[ZMC, "reusable"] = ""
    for table in tables:
        name = table.name.removesuffix("-base.dtb.table")
        for dtb in (Path(f"work/{name}-stock.dtb"), Path(f"dist/{name}.dtb")):
            actual = layout(dtb)
            delta = expected.items() ^ actual.items()
            if delta:
                raise ValueError(f"{dtb}: LK memory layout mismatch: {sorted(delta)}")
    print("All DT overlays match Xiaomi firmware reservations and SSMR feature sizes")


def copy_identity(dtb):
    # Only the board identity, not any controller, memory map or LK tags.
    for prop in ("compatible", "model"):
        value = subprocess.check_output(["fdtget", "-t", "bx", "work/pissarro-k16-lk-stock.dtb",
                                         "/", prop], text=True)
        subprocess.run(["fdtput", "-t", "bx", dtb, "/", prop, *value.split()], check=True)


def prepare_vm():
    dtb = Path("work/ram.dtb")
    subprocess.run(["qemu-system-aarch64", "-machine", f"virt,gic-version=3,dumpdtb={dtb}",
                    "-cpu", os.environ["QEMU_CPU"], "-smp", "2", "-m", "4096", "-display", "none", "-nic", "none"],
                   check=True)
    copy_identity(dtb)
    # No SoC devices or executable firmware. The base tree requests dynamic
    # allocations only. Do not transfer a phone's physical addresses to virt.
    for (node, prop), value in layout("work/pissarro-k16-lk-stock.dtb").items():
        if prop == "reg":
            raise ValueError(f"Unexpected static reservation: {node}")
        subprocess.run(["fdtput", "-p", "-t", "bx", dtb, node, prop, *value.split()], check=True)

    def prop(name, key, *words, fmt="x"):
        subprocess.run(["fdtput", "-p", "-t", fmt, dtb, f"{RESERVED}/{name}", key, *words], check=True)

    # A fixed LK region and an unmarked dynamic region must stay out of CMA.
    for name in ("fixed@9c000000", "unmarked"):
        prop(name, "compatible", "mediatek,zone_movable_cma", fmt="s")
    prop("fixed@9c000000", "reg", "0", "9c000000", "0", "1000000")
    prop("fixed@9c000000", "reusable")
    prop("unmarked", "size", "0", "1000000")
    prop("unmarked", "alignment", "0", "1000000")
    prop("log@9df00000", "reg", "0", "9df00000", "0", "100000")
    prop("log@9df00000", "no-map")


if __name__ == "__main__":
    if os.getenv("GITHUB_ACTIONS") != "true":
        raise SystemExit("Use GitHub Actions")
    prepare_vm()
