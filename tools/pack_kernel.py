#!/usr/bin/env python3
"""Wrap a raw Xtensa LX6 kernel image in the CCORE X32 12-byte header.

This utility only writes the container header. It does NOT compile, validate,
relocate, or make a kernel binary position-independent.
"""

from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

MAGIC = b"CC32"
HEADER = struct.Struct("<4sII")
MAX_KERNEL_SIZE = 2 * 1024 * 1024


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Create a CCORE X32 CCOREINIT.SYS image from a raw kernel binary."
    )
    parser.add_argument("input", type=Path, help="Raw Xtensa LX6 kernel binary")
    parser.add_argument("output", type=Path, help="Output CCOREINIT.SYS file")
    parser.add_argument(
        "--entry-offset",
        type=lambda value: int(value, 0),
        required=True,
        help="Byte offset of the kernel entry function (decimal or 0x-prefixed)",
    )
    args = parser.parse_args()

    try:
        payload = args.input.read_bytes()
    except OSError as exc:
        print(f"Error: cannot read input file: {exc}", file=sys.stderr)
        return 1

    if not payload:
        print("Error: kernel payload is empty.", file=sys.stderr)
        return 1

    if len(payload) > MAX_KERNEL_SIZE:
        print(
            f"Error: kernel payload exceeds the {MAX_KERNEL_SIZE}-byte file limit.",
            file=sys.stderr,
        )
        return 1

    if args.entry_offset < 0 or args.entry_offset >= len(payload):
        print("Error: entry offset is outside the payload.", file=sys.stderr)
        return 1

    if args.entry_offset & 1:
        print("Error: Xtensa entry offset must be 2-byte aligned.", file=sys.stderr)
        return 1

    image = HEADER.pack(MAGIC, len(payload), args.entry_offset) + payload

    try:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_bytes(image)
    except OSError as exc:
        print(f"Error: cannot write output file: {exc}", file=sys.stderr)
        return 1

    print(f"Created: {args.output}")
    print(f"Payload: {len(payload)} bytes")
    print(f"Entry:   0x{args.entry_offset:08X}")
    print("Magic:   CC32")
    print("Note: the payload must already be valid position-independent Xtensa LX6 code.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
