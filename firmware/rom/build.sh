#!/bin/sh
set -eu
tools=${ARM_TOOLCHAIN_PREFIX:-arm-none-eabi-}
output=${1:-dothunt2.gba}
game=${2:-dot-hunt.s}
case "$game" in
    dot-hunt.s|lane-dash.s|signal-match.s) size=1024 ;;
    tf-map-probe.s) size=2097152 ;;
    *) echo "Unknown YaKa cartridge: $game" >&2; exit 2 ;;
esac
source_dir=$(dirname "$0")
temp=$(mktemp -d)
trap 'rm -f "$temp/game.o" "$temp/game.elf" "$temp/game.bin"; rmdir "$temp"' EXIT
"${tools}as" -I "$source_dir" -o "$temp/game.o" "$source_dir/$game"
"${tools}ld" -Ttext 0x08000000 --entry=_start -o "$temp/game.elf" "$temp/game.o"
"${tools}objcopy" -O binary "$temp/game.elf" "$temp/game.bin"
python3 - "$temp/game.bin" "$output" "$size" <<'PY'
from pathlib import Path
import sys

source = bytearray(Path(sys.argv[1]).read_bytes())
size = int(sys.argv[3])
if len(source) > size:
    raise SystemExit(f"The test ROM must fit in {size} bytes")
source.extend(bytes(size - len(source)))
source[0xBD] = (-0x19 - sum(source[0xA0:0xBD])) & 0xff
Path(sys.argv[2]).write_bytes(source)
PY
