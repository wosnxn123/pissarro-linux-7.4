# SPDX-License-Identifier: GPL-2.0-only
"""Join MT6877's nominal per-CPU uPower data to the B25G firmware indices."""
from pathlib import Path
import re


root = Path("work/sources/rely/drivers/misc/mediatek/base/power")
source = (root / "include/upower_v2/mtk_unified_power_data_mt6877.h").read_text()
opp = (Path("work/include") / "mt6877-opp.h").read_text()
volts = {(rail, int(index)): int(value) for index, rail, value in re.findall(
    r"#define CPU_DVFS_VOLT(\d+)_(VPROC[12])_B25G\s+(\d+)", opp)}

# uPower orders the rows slow to fast. The six nominal leakage bins agree
# in these two tables; do not silently choose one if the input changes.
print("/* MediaTek MT6877 B25G uPower, nominal dynamic + leakage, in uW. */")
print("static const unsigned int b25g_active_uw[][16] = {")
for name, rail in (("l", "VPROC1"), ("b", "VPROC2")):
    body = source.split(f"struct upower_tbl upower_tbl_{name}_B25G = {{", 1)[1].split(".lkg_idx", 1)[0]
    rows = re.findall(r"\.volt = (\d+), \.dyn_pwr = (\d+),\s*\.lkg_pwr = \{([^}]+)\}", body)
    if len(rows) != 16:
        raise ValueError(f"{rail}: expected 16 per-core power states")
    powers = []
    for i, (voltage, dynamic, leakage) in enumerate(reversed(rows)):
        bins = [int(v) for v in leakage.split(",")]
        if int(voltage) != volts[rail, i] or len(bins) != 6 or len(set(bins)) != 1:
            raise ValueError(f"{rail} OPP {i}: inconsistent uPower inputs")
        powers.append(int(dynamic) + bins[0])
    print("\t{ " + ", ".join(map(str, powers)) + " },")
print("};")
