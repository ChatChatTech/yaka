"""Recover a cart's last valid 32 KiB save from its raw SRAM partition dump."""

import argparse
from pathlib import Path
import struct
import zlib

PAGE_BYTES = 4096
DATA_BYTES = 32768
WORKING_PAGES = 8
SLOT_PAGES = 9
MAGIC = 0x314D5253


def slots(image, rom_crc):
    for slot in range(2):
        offset = (WORKING_PAGES + SLOT_PAGES * slot) * PAGE_BYTES
        header = image[offset:offset + 20]
        magic, sequence, cartridge, body_crc, header_crc = struct.unpack("<5I", header)
        data = image[offset + PAGE_BYTES:offset + PAGE_BYTES + DATA_BYTES]
        if (
            magic == MAGIC
            and cartridge == rom_crc
            and zlib.crc32(header[:16]) == header_crc
            and zlib.crc32(data) == body_crc
        ):
            print(f"slot={slot} seq={sequence} bytes={len(data)} crc={body_crc:08x}")
            yield slot, sequence, data


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("partition", type=Path)
    parser.add_argument("rom_crc", type=lambda s: int(s, 16))
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    image = args.partition.read_bytes()
    if len(image) != (WORKING_PAGES + 2 * SLOT_PAGES) * PAGE_BYTES:
        parser.error("expected a 104 KiB raw SRAM partition")
    latest = None
    for record in slots(image, args.rom_crc):
        if latest is None or 0 < (record[1] - latest[1]) % (1 << 32) < (1 << 31):
            latest = record
    if latest is None:
        raise SystemExit("no valid committed save for this ROM")
    with args.output.open("xb") as out:
        out.write(latest[2])
    print(f"exported_slot={latest[0]} sequence={latest[1]} file={args.output}")


if __name__ == "__main__":
    main()
