#!/usr/bin/env python3
"""Pack Perch .pi8 and .pamb assets into a read-only PRCH partition image.

Header layout (little-endian, 16 bytes + 12 * 8 bytes = 112 bytes):
  magic[4]     = b"PRCH"
  version      = uint16 (1)
  count        = uint16 (12)
  total_size   = uint32 (total byte length of packed image)
  crc32        = uint32 (IEEE CRC32 over payload bytes starting at offset 112)
  entries[12]  = 12 x (uint32 offset, uint32 size), offsets 4-byte aligned
"""
from __future__ import annotations

import argparse
import pathlib
import struct
import zlib

MAX_PARTITION_BYTES = 0xE0000  # 896 KiB at 0x620000

ASSET_NAMES = (
    # Slots 0..5: 240x168 PI8 scene images
    "scene_rain.pi8",
    "scene_ocean.pi8",
    "scene_wind.pi8",
    "scene_stream.pi8",
    "scene_birds.pi8",
    "scene_fire.pi8",
    # Slots 6..11: 24 kHz mono Opus PAMB ambient beds
    "forest_rain.pamb",
    "ocean_waves.pamb",
    "forest_wind.pamb",
    "mountain_stream.pamb",
    "birdsong_chorus.pamb",
    "fireplace_crackling.pamb",
)

HEADER_FMT = "<4sHHII"
ENTRY_FMT = "<II"
HEADER_BYTES = struct.calcsize(HEADER_FMT)
ENTRY_BYTES = struct.calcsize(ENTRY_FMT)
TABLE_BYTES = HEADER_BYTES + len(ASSET_NAMES) * ENTRY_BYTES


def pack_assets(assets_dir: pathlib.Path, out_path: pathlib.Path) -> tuple[int, int]:
    entries: list[tuple[int, int]] = []
    payload = bytearray()

    for idx, name in enumerate(ASSET_NAMES):
        data = (assets_dir / name).read_bytes()
        if idx < 6:
            if len(data) < 520 or data[:4] != b"PI8\x00":
                raise ValueError(f"{name}: invalid PI8 header")
        else:
            if len(data) < 12 or data[:4] != b"PAMB":
                raise ValueError(f"{name}: invalid PAMB header")

        offset = TABLE_BYTES + len(payload)
        entries.append((offset, len(data)))
        payload.extend(data)
        pad = (-len(payload)) & 3
        if pad:
            payload.extend(b"\x00" * pad)

    total_size = TABLE_BYTES + len(payload)
    if total_size > MAX_PARTITION_BYTES:
        raise ValueError(f"perch_res.bin ({total_size} B) exceeds 0x{MAX_PARTITION_BYTES:X} B limit")

    crc = zlib.crc32(payload) & 0xFFFFFFFF
    header = struct.pack(HEADER_FMT, b"PRCH", 1, len(ASSET_NAMES), total_size, crc)
    table = b"".join(struct.pack(ENTRY_FMT, off, sz) for off, sz in entries)

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(header + table + payload)
    return total_size, crc


def verify_image(path: pathlib.Path) -> None:
    raw = path.read_bytes()
    if len(raw) < TABLE_BYTES or len(raw) > MAX_PARTITION_BYTES:
        raise ValueError(f"invalid image size: {len(raw)}")
    magic, version, count, total_size, crc = struct.unpack_from(HEADER_FMT, raw, 0)
    if magic != b"PRCH" or version != 1 or count != len(ASSET_NAMES):
        raise ValueError(f"invalid header: {magic!r} v{version} count={count}")
    if total_size != len(raw):
        raise ValueError(f"total_size mismatch: header={total_size} actual={len(raw)}")
    if (zlib.crc32(raw[TABLE_BYTES:]) & 0xFFFFFFFF) != crc:
        raise ValueError("CRC32 mismatch")
    for idx in range(count):
        off, sz = struct.unpack_from(ENTRY_FMT, raw, HEADER_BYTES + idx * ENTRY_BYTES)
        if off < TABLE_BYTES or (off & 3) != 0 or off + sz > total_size:
            raise ValueError(f"slot {idx} bounds invalid: off={off} sz={sz}")
        chunk = raw[off : off + sz]
        if idx < 6 and (sz < 520 or chunk[:4] != b"PI8\x00"):
            raise ValueError(f"slot {idx} PI8 header invalid")
        if idx >= 6 and (sz < 12 or chunk[:4] != b"PAMB"):
            raise ValueError(f"slot {idx} PAMB header invalid")


def main() -> None:
    ap = argparse.ArgumentParser(description="Pack or verify Perch external resource partition.")
    ap.add_argument("--assets-dir", type=pathlib.Path, required=True)
    ap.add_argument("--output", type=pathlib.Path, required=True)
    ap.add_argument("--verify", action="store_true")
    args = ap.parse_args()
    if args.verify:
        verify_image(args.output)
        print(f"Verified {args.output}: {args.output.stat().st_size} bytes")
    else:
        total, crc = pack_assets(args.assets_dir, args.output)
        verify_image(args.output)
        print(f"Packed {args.output}: {total} / {MAX_PARTITION_BYTES} bytes, crc32=0x{crc:08x}")


if __name__ == "__main__":
    main()
