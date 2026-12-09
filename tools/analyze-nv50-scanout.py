#!/usr/bin/env python3
"""Compare a NovaOS diagnostic scanout dump with the compositor's frame."""
import argparse
from pathlib import Path
import struct


def load_dump(path):
    data = path.read_bytes()
    signature, *fields = data[:512].split(b"\0", 1)[0].decode("ascii").splitlines()
    if signature != "NOVA_SCANOUT_V1":
        raise ValueError("the USB has no completed scanout capture")
    meta = {key: int(value, 0) for key, value in (line.split("=") for line in fields)}
    width, height = meta["width"], meta["height"]
    if not (0 < width <= 4096 and 0 < height <= 4096):
        raise ValueError("invalid framebuffer dimensions")
    images = []
    for name in ("raw", "expected"):
        start, size = meta[f"{name}_offset"], meta[f"{name}_bytes"]
        if start < 512 or size <= 0 or start + size > len(data):
            raise ValueError(f"{name} framebuffer is outside the capture")
        images.append(data[start:start + size])
    if len(images[1]) != width * height * 4:
        raise ValueError("compositor framebuffer has an invalid size")
    return meta, *images


def tiled(raw, width, height, columns, rows, physical_order=False):
    if not columns or rows < 4 or rows & (rows - 1) or columns * 16 < width:
        return None
    if ((height + rows - 1) // rows) * columns * rows * 64 > len(raw):
        return None
    image = bytearray()
    for y in range(height):
        first = ((y // rows) * columns * rows + y % rows) * 64
        for x in range(0, width, 16):
            start = first + (x // 16) * rows * 64
            count = min(16, width - x)
            if physical_order:
                row = y % rows
                row_index = ((row & 1) << 1) | ((row & 2) << 2) | ((row & ~3) << 4)
                start -= row * 64
                for col in range(count):
                    index = row_index | (col & 1) | ((col & 2) << 1) | ((col & 12) << 2)
                    offset = start + index * 4
                    image.extend(raw[offset:offset + 4])
            else:
                image.extend(raw[start:start + count * 4])
    return image


def linear(raw, width, height, pitch):
    if pitch < width * 4 or (height - 1) * pitch + width * 4 > len(raw):
        return None
    return b"".join(raw[y * pitch:y * pitch + width * 4] for y in range(height))


def tile_bit_order(raw, expected, width, rows):
    """Infer bit positions from unique pixels in the first full tile."""
    if width < 16 or rows < 4 or len(expected) < width * rows * 4 or len(raw) < rows * 64:
        return None
    tile = {
        expected[(y * width + x) * 4:(y * width + x) * 4 + 3]: (x, y)
        for y in range(rows) for x in range(16)
    }
    if len(tile) != rows * 16:
        return None
    positions = {}
    for i in range(rows * 16):
        coordinate = tile.get(raw[i * 4:i * 4 + 3])
        if coordinate is None or coordinate in positions:
            return None
        positions[coordinate] = i
    xmask = [positions[1 << bit, 0] ^ positions[0, 0] for bit in range(4)]
    ymask = [positions[0, 1 << bit] ^ positions[0, 0] for bit in range(rows.bit_length() - 1)]
    if not all(mask and not (mask & (mask - 1)) for mask in xmask + ymask):
        return None
    return [mask.bit_length() - 1 for mask in xmask], [mask.bit_length() - 1 for mask in ymask]


def write_bmp(path, width, height, data):
    header = struct.pack("<2sIHHI", b"BM", 54 + len(data), 0, 0, 54)
    info = struct.pack("<IiiHHIIiiII", 40, width, -height, 1, 32, 0, len(data), 0, 0, 0, 0)
    path.write_bytes(header + info + data)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    try:
        meta, raw, expected = load_dump(args.capture)
    except (OSError, ValueError, KeyError) as error:
        parser.error(str(error))
    w, h = meta["width"], meta["height"]
    args.out.mkdir(parents=True, exist_ok=True)
    write_bmp(args.out / "compositor.bmp", w, h, expected)
    candidates = {
        f"linear-{pitch}": linear(raw, w, h, pitch)
        for pitch in (meta["source_pitch"], meta["cpu_pitch"])
    }
    rows = meta["tile_rows"]
    columns = meta["tile_columns"]
    candidates[f"tesla-{columns}x{rows}"] = tiled(raw, w, h, columns, rows)
    candidates[f"mcp79-physical-{columns}x{rows}"] = tiled(raw, w, h, columns, rows, physical_order=True)
    if meta.get("pattern"):
        order = tile_bit_order(raw, expected, w, rows)
        if order:
            print(f"First tile dword address bits, least-significant coordinate bit first: x={order[0]} y={order[1]}")
        else:
            print("First raw tile does not match the coordinate pattern as a bit permutation")
    for name, image in candidates.items():
        if image is None:
            continue
        write_bmp(args.out / f"{name}.bmp", w, h, image)
        matches = sum(image[i:i+3] == expected[i:i+3] for i in range(0, len(expected), 4))
        print(f"{name}: {matches / (w * h):.2%} RGB pixel match")


if __name__ == "__main__":
    main()
