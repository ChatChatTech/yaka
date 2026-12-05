#!/bin/sh
set -eu
if [ "$#" -ne 4 ]; then
    echo "Usage: sh run.sh /path/to/mgba /path/to/libmgba.a /path/to/UCITYP.GBA /path/to/output" >&2
    exit 2
fi
source_dir=$(cd "$(dirname "$0")" && pwd)
upstream=$(realpath "$1")
library=$(realpath "$2")
rom=$(realpath "$3")
mkdir -p "$4"
output=$(realpath "$4")
mkdir -p "$output/baseline" "$output/paged" "$output/core/src/gba"
cp "$upstream/src/gba/memory.c" "$upstream/src/gba/savedata.c" "$output/core/src/gba/"
patch --batch -p1 -d "$output/core" < "$source_dir/mgba-paged-sram-host.patch"
flags="-O2 -DMINIMAL_CORE=2 -DM_CORE_GBA -DDISABLE_THREADING -DCOLOR_16_BIT -DCOLOR_5_6_5"
cc $flags -I"$upstream/include" "$source_dir/trace_ucity.c" "$library" -lm -o "$output/trace-standard"
cc $flags -DHIYAKA_HOST_PAGED_SRAM -I"$upstream/include" -I"$upstream/src" \
    -I"$(dirname "$library")/include" -I"$source_dir" "$source_dir/trace_ucity.c" \
    "$output/core/src/gba/memory.c" "$output/core/src/gba/savedata.c" \
    "$source_dir/sram_store.c" "$library" -lm -o "$output/trace-paged"
(cd "$output/baseline" && ../trace-standard "$rom" > replay.log)
(cd "$output/paged" && ../trace-paged "$rom" > replay.log)
for f in ucity-sram.trace ucity-final.sav frame-0430.ppm frame-0555.ppm frame-0800.ppm frame-1210.ppm frame-1290.ppm frame-2000.ppm; do
    cmp "$output/baseline/$f" "$output/paged/$f"
done
echo "PASS original versus paged mGBA trace, six frame buffers including the reloaded city, and 32 KiB save after reopen"
cat "$output/paged/replay.log"
if [ -e "$output/paged/extracted.sav" ]; then
    mv "$output/paged/extracted.sav" "$output/paged/extracted.previous.sav"
fi
python3 "$source_dir/decode_flash.py" "$output/paged/committed-nor.bin" 340e5818 "$output/paged/extracted.sav"
cmp "$output/baseline/ucity-final.sav" "$output/paged/extracted.sav"
sha256sum "$output/paged/ucity-final.sav" "$output/paged/ucity-sram.trace"
cc -std=c11 -O2 -Wall -Wextra -Werror -pedantic \
    "$source_dir/test_sram_store.c" "$source_dir/sram_store.c" -o "$output/test-store"
"$output/test-store" "$output/baseline/ucity-sram.trace" "$output/baseline/ucity-final.sav"
