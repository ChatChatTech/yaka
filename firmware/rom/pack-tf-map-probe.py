"""Pack a byte-verified sparse cartridge for the opt-in board test image."""
from pathlib import Path
import sys
import zlib

rom = Path(sys.argv[1]).read_bytes()
if len(rom) != 0x200000 or zlib.crc32(rom) != 0x5FD0EE57:
    raise SystemExit("Unexpected 2 MiB TF map probe image")
head, code = rom[:256], rom[0x180000:0x180100]
if any(rom[256:0x180000]) or any(rom[0x180100:]):
    raise SystemExit("Unexpected populated area in the sparse probe")
Path(sys.argv[2]).write_bytes(head + code)
