#!/usr/bin/env python3
"""Pack raw binary files into CIVB v1 random-access raw-deflate block containers.

Format (little-endian):
  Header (24 bytes):
    magic[4]        = b"CIVB"
    version (u16)   = 1
    reserved (u16)  = 0
    raw_size (u32)
    block_raw_size (u32)  = 25200 (24 * 1050 bytes = 24 exact 1400-char base64 chunks)
    block_count (u32)
    raw_crc32 (u32)       (IEEE CRC32 matching zlib.crc32 / esp_rom_crc32_le)

  Index table (block_count * 12 bytes):
    offset (u32)          (byte offset from start of container)
    stored_size (u32)
    flags (u32)           (bit 0: raw-deflate wbits=-15; 0: stored raw)

  Block payloads follow immediately after the index table.
"""
from __future__ import annotations

import argparse
import base64
import hashlib
import struct
import sys
import zlib
from pathlib import Path

MAGIC = b"CIVB"
VERSION = 1
HEADER_STRUCT = struct.Struct("<4sHHIIII")
ENTRY_STRUCT = struct.Struct("<III")
DEFAULT_BLOCK_RAW_SIZE = 24 * 1050  # 25200 bytes
RAW_CHUNK_SIZE = 1050               # 1050 / 3 * 4 == 1400 base64 chars
FLAG_DEFLATE_RAW = 1


def deflate_raw(data: bytes, level: int = 9) -> bytes:
    comp = zlib.compressobj(level=level, method=zlib.DEFLATED, wbits=-15)
    return comp.compress(data) + comp.flush()


def inflate_raw(data: bytes) -> bytes:
    return zlib.decompress(data, -15)


def pack_bytes(raw: bytes, block_raw_size: int = DEFAULT_BLOCK_RAW_SIZE, level: int = 9) -> bytes:
    if block_raw_size <= 0 or (block_raw_size % 3) != 0:
        raise ValueError("block_raw_size must be a positive multiple of 3")
    raw_size = len(raw)
    raw_crc = zlib.crc32(raw) & 0xFFFFFFFF
    block_count = (raw_size + block_raw_size - 1) // block_raw_size if raw_size else 0

    header_and_index = HEADER_STRUCT.size + block_count * ENTRY_STRUCT.size
    entries: list[bytes] = []
    payloads: list[bytes] = []
    cursor = header_and_index

    for i in range(block_count):
        start = i * block_raw_size
        chunk = raw[start : start + block_raw_size]
        compressed = deflate_raw(chunk, level=level)
        if len(compressed) < len(chunk):
            stored = compressed
            flags = FLAG_DEFLATE_RAW
        else:
            stored = chunk
            flags = 0
        entries.append(ENTRY_STRUCT.pack(cursor, len(stored), flags))
        payloads.append(stored)
        cursor += len(stored)

    header = HEADER_STRUCT.pack(
        MAGIC, VERSION, 0, raw_size, block_raw_size, block_count, raw_crc
    )
    return b"".join([header, *entries, *payloads])


def unpack_bytes(container: bytes) -> tuple[bytes, int]:
    if len(container) < HEADER_STRUCT.size:
        raise ValueError("CIVB container truncated (header)")
    magic, version, reserved, raw_size, block_raw_size, block_count, raw_crc = (
        HEADER_STRUCT.unpack_from(container, 0)
    )
    if magic != MAGIC or version != VERSION or reserved != 0:
        raise ValueError("invalid CIVB magic/version")
    if block_raw_size == 0 or (block_raw_size % 3) != 0:
        raise ValueError("invalid block_raw_size")
    expected_blocks = (raw_size + block_raw_size - 1) // block_raw_size if raw_size else 0
    if block_count != expected_blocks:
        raise ValueError(f"block_count mismatch: {block_count} != {expected_blocks}")
    index_end = HEADER_STRUCT.size + block_count * ENTRY_STRUCT.size
    if len(container) < index_end:
        raise ValueError("CIVB container truncated (index)")

    out = bytearray()
    for i in range(block_count):
        off, stored_size, flags = ENTRY_STRUCT.unpack_from(
            container, HEADER_STRUCT.size + i * ENTRY_STRUCT.size
        )
        if off < index_end or off + stored_size > len(container):
            raise ValueError(f"block {i} out of bounds")
        expected_raw = min(block_raw_size, raw_size - i * block_raw_size)
        stored = container[off : off + stored_size]
        if flags == FLAG_DEFLATE_RAW:
            block = inflate_raw(stored)
        elif flags == 0:
            block = stored
        else:
            raise ValueError(f"block {i} unknown flags {flags:#x}")
        if len(block) != expected_raw:
            raise ValueError(f"block {i} decoded size {len(block)} != {expected_raw}")
        out.extend(block)

    actual_crc = zlib.crc32(out) & 0xFFFFFFFF
    if actual_crc != raw_crc:
        raise ValueError(f"CRC32 mismatch: {actual_crc:#010x} != {raw_crc:#010x}")
    return bytes(out), block_raw_size


def verify_container(container: bytes, reference_raw: bytes | None = None) -> tuple[int, int, int]:
    raw, block_raw_size = unpack_bytes(container)
    if reference_raw is not None and raw != reference_raw:
        raise ValueError("decoded payload differs from reference raw input")
    full_b64 = base64.b64encode(raw)
    chunk_count = (len(raw) + RAW_CHUNK_SIZE - 1) // RAW_CHUNK_SIZE if raw else 0
    for idx in range(chunk_count):
        raw_slice = raw[idx * RAW_CHUNK_SIZE : (idx + 1) * RAW_CHUNK_SIZE]
        b64_slice = base64.b64encode(raw_slice)
        expected = full_b64[idx * 1400 : (idx + 1) * 1400]
        if b64_slice != expected:
            raise ValueError(f"base64 chunk {idx} mismatch vs full base64 stream")
    return len(raw), len(container), block_raw_size


def _format_c_bytes(digest: bytes) -> str:
    rows = []
    for i in range(0, len(digest), 8):
        rows.append("    " + ", ".join(f"0x{b:02x}u" for b in digest[i : i + 8]) + ",")
    return "\n".join(rows)


def render_manifest_header(tpl_path: Path, apply_path: Path) -> str:
    tpl_raw, _ = unpack_bytes(tpl_path.read_bytes())
    apply_raw, _ = unpack_bytes(apply_path.read_bytes())

    tpl_crc = zlib.crc32(tpl_raw) & 0xFFFFFFFF
    apply_crc = zlib.crc32(apply_raw) & 0xFFFFFFFF
    tpl_sha = hashlib.sha256(tpl_raw).digest()
    apply_sha = hashlib.sha256(apply_raw).digest()

    return (
        "/* Generated by components/passport_civ/tools/pack_civ_assets.py - DO NOT EDIT BY HAND. */\n"
        "#pragma once\n"
        "\n"
        "#include <stdint.h>\n"
        "\n"
        f"#define CIV_DEFAULT_TPL_RAW_SIZE {len(tpl_raw)}u\n"
        f"#define CIV_DEFAULT_TPL_CRC32 0x{tpl_crc:08x}u\n"
        f'#define CIV_DEFAULT_TPL_SHA256_HEX "{tpl_sha.hex()}"\n'
        "static const uint8_t CIV_DEFAULT_TPL_SHA256[32] = {\n"
        f"{_format_c_bytes(tpl_sha)}\n"
        "};\n"
        "\n"
        f"#define CIV_DEFAULT_APPLY_RAW_SIZE {len(apply_raw)}u\n"
        f"#define CIV_DEFAULT_APPLY_CRC32 0x{apply_crc:08x}u\n"
        f'#define CIV_DEFAULT_APPLY_SHA256_HEX "{apply_sha.hex()}"\n'
        "static const uint8_t CIV_DEFAULT_APPLY_SHA256[32] = {\n"
        f"{_format_c_bytes(apply_sha)}\n"
        "};\n"
    )


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("input", type=Path, nargs="?", help="Input raw file or CIVB container (with --verify)")
    ap.add_argument("output", type=Path, nargs="?", help="Output .civb file path")
    ap.add_argument("--block-size", type=int, default=DEFAULT_BLOCK_RAW_SIZE)
    ap.add_argument("--level", type=int, default=9)
    ap.add_argument("--verify", action="store_true", help="Verify an existing CIVB container")
    ap.add_argument("--reference", type=Path, help="Optional raw reference file for --verify")
    ap.add_argument("--emit-manifest", type=Path, help="Write C integrity manifest header")
    ap.add_argument("--check-manifest", type=Path, help="Verify C integrity manifest header matches assets")
    ap.add_argument("--tpl", type=Path, help="Path to civ_tpl.civb (for manifest modes)")
    ap.add_argument("--apply", type=Path, help="Path to civ_apply.civb (for manifest modes)")
    args = ap.parse_args()

    if args.emit_manifest or args.check_manifest:
        if not args.tpl or not args.apply:
            ap.error("--tpl and --apply are required with --emit-manifest / --check-manifest")
        rendered = render_manifest_header(args.tpl, args.apply)
        if args.emit_manifest:
            args.emit_manifest.parent.mkdir(parents=True, exist_ok=True)
            args.emit_manifest.write_text(rendered, encoding="utf-8")
            print(f"wrote manifest: {args.emit_manifest}")
            return 0
        actual = args.check_manifest.read_text(encoding="utf-8")
        if actual != rendered:
            print(f"ERROR: manifest mismatch: {args.check_manifest}", file=sys.stderr)
            return 1
        print(f"manifest OK: {args.check_manifest}")
        return 0

    if not args.input:
        ap.error("input path is required")

    data = args.input.read_bytes()
    if args.verify:
        ref = args.reference.read_bytes() if args.reference else None
        raw_size, c_size, b_size = verify_container(data, ref)
        print(
            f"CIVB OK: {args.input.name} raw={raw_size} packed={c_size} "
            f"block={b_size} ratio={c_size * 100.0 / max(1, raw_size):.1f}%"
        )
        return 0

    if not args.output:
        ap.error("output path is required when packing")

    container = pack_bytes(data, block_raw_size=args.block_size, level=args.level)
    verify_container(container, data)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(container)
    print(
        f"packed {args.input.name} -> {args.output.name}: "
        f"raw={len(data)} packed={len(container)} "
        f"ratio={len(container) * 100.0 / max(1, len(data)):.1f}%"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
