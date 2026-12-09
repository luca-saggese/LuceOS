#!/usr/bin/env python3
"""Check captured NV50 display DMA bounds, without emulating the GPU."""
import argparse
from pathlib import Path
import re

CORE = re.compile(
    r"NV50 after source visibility head (\d+) armed: .*?core offset (0x[0-9a-f]+)"
    r" size (\d+)x(\d+) storage ([0-9a-f]+) params ([0-9a-f]+) ISO ([0-9a-f]+)"
)
DMA = re.compile(
    r"NV50 after source visibility DMA handle=([0-9a-f]+) context=([0-9a-f]+)"
    r" object=[0-9a-f]+ flags=[0-9a-f]+ kind=([0-9a-f]+) target=(\d+)"
    r" base=(0x[0-9a-f]+) limit=(0x[0-9a-f]+)"
)


def surface_span(width, height, storage):
    pitch_units = (storage >> 8) & 0x3ff
    if not width or not height or not pitch_units:
        return None
    if storage & (1 << 20):  # PITCH, in 256-byte units
        pitch = pitch_units * 256
        return (height - 1) * pitch + width * 4 if pitch >= width * 4 else None
    block_height = storage & 0xf
    columns = (width * 4 + 63) // 64
    if block_height > 5 or pitch_units < columns:
        return None
    rows_per_block = 4 << block_height
    # Include the complete final GOB. Low-level dword order inside it
    # does not alter this upper bound.
    tile_rows, row_in_tile = divmod(height - 1, rows_per_block)
    last_tile = tile_rows * pitch_units + columns - 1
    return (last_tile * rows_per_block + (row_in_tile | 3) + 1) * 64


def check_trace(log):
    objects = {}
    for handle, context, kind, target, base, limit in DMA.findall(log):
        if int(context, 16) >> 28 == 0:  # Core channel only
            objects[int(handle, 16)] = (int(kind, 16), int(target), int(base, 16), int(limit, 16))
    found = False
    valid = True
    for head, offset, width, height, storage, params, handle in CORE.findall(log):
        handle = int(handle, 16)
        if not handle:
            continue
        found = True
        offset, width, height = int(offset, 16), int(width), int(height)
        span = surface_span(width, height, int(storage, 16))
        desc = objects.get(handle)
        if not desc or desc[1] != 1 or int(params, 16) != 0xcf00 or span is None:
            print(f"Core head {head}, ISO {handle:08x}: insufficient data for a VRAM/BGRA bounds check")
            valid = False
            continue
        kind, _, base, limit = desc
        first, last = base + offset, base + offset + span - 1
        fits = base <= first <= last <= limit
        print(f"Core head {head}, ISO {handle:08x}, kind {kind:02x}: "
              f"surface {first:#x}..{last:#x} ({span:,} bytes), DMA {base:#x}..{limit:#x} "
              f"({max(0, limit - base + 1):,} bytes): {'fits' if fits else 'out of bounds'}")
        valid &= fits
    if not found:
        print("No armed Core surface in the captured trace")
    return found and valid


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bootlog", type=Path)
    args = parser.parse_args()
    return 0 if check_trace(args.bootlog.read_text(errors="replace")) else 1


if __name__ == "__main__":
    raise SystemExit(main())
