# SPDX-License-Identifier: GPL-2.0-only
"""Private nbdkit Python backend for Xiaomi's unmodified logical partitions."""
from bisect import bisect_right
import json
import os
from pathlib import Path

from stock_ota import materialize

API_VERSION = 2
root = Path(os.environ["OTA_WORK"])
operations = {offset: spec for offset, spec in json.loads((root / "deferred.json").read_text())}
starts = sorted(operations)
readset = root.parent / "ota-readset"


def open(readonly):
    return os.open(root / "disk", os.O_RDWR)


def close(fd):
    os.close(fd)


def get_size(fd):
    return os.fstat(fd).st_size


def pread(fd, buf, offset, flags):
    # nbdkit-python serializes requests. Resolve and cache only the operations
    # overlapping this read; gaps belong to the local GPT/metadata/super tables.
    i = max(0, bisect_right(starts, offset) - 1)
    while i < len(starts) and starts[i] < offset + len(buf):
        start = starts[i]
        spec = operations.get(start)
        if spec and start + spec[-1] > offset:
            materialize(fd, start, spec)
            del operations[start]
            # The Actions cache receives offsets only, never Xiaomi bytes.
            with readset.open("a") as hints:
                hints.write(f"{spec[0]}\n")
        i += 1
    if os.preadv(fd, [buf], offset) != len(buf):
        raise OSError("short read from OTA cache")
