#!/bin/sh
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
build=${1:-"$root/build"}
case "$build" in /*) ;; *) build="$PWD/$build" ;; esac
mkdir -p "$build"
upstream="$build/upstream-mgba"
pin=26b7884bc25a5933960f3cdcd98bac1ae14d42e2
if [ ! -d "$upstream/.git" ]; then
    git clone --depth 1 --branch 0.10.5 \
        "${MGBA_SOURCE_REPOSITORY:-https://github.com/mgba-emu/mgba.git}" "$upstream"
fi
test "$(git -C "$upstream" rev-parse HEAD)" = "$pin"
patch="$root/mgba-c6-audio-buffer.patch"
if ! git -C "$upstream" apply --reverse --check "$patch" >/dev/null 2>&1; then
    git -C "$upstream" apply "$patch"
fi
test "$(git -C "$upstream" diff --name-only)" = src/gb/audio.c
if [ ! -e "$build/sdkconfig" ]; then
    cp "$root/sdkconfig.release" "$build/sdkconfig"
fi

cd "$root"
idf.py -B "$build" \
  -DIDF_TARGET=esp32c6 -DPROJECT_VER=0.2.0 \
  -DSDKCONFIG="$build/sdkconfig" -DSDKCONFIG_DEFAULTS="$root/sdkconfig.defaults;$root/board.defaults" \
  -DMGBA_SOURCE_DIR="$upstream" -DMGBA_CODEC_SOURCE_DIR="$root/vendor/esp_codec_dev" \
  -DMGBA_LCD_PARLIO=ON -DMGBA_LCD_SYNTH_CLOCK=ON -DMGBA_LCD_SCLK_HZ=40000000 \
  -DMGBA_CPU_OPTIMIZE_SPEED=ON -DMGBA_LCD_BATCH_ROWS=2 -DMGBA_GBA_GAME_MODE=ON \
  -DMGBA_GAME_ROM="$root/assets/dothunt2.gba" \
  -DMGBA_LANE_DASH_ROM="$root/assets/lanedash.gba" \
  -DMGBA_SIGNAL_MATCH_ROM="$root/assets/signalm.gba" \
  -DMGBA_GAME_AUDIO=ON -DMGBA_GAME_AUTOTEST=OFF -DMGBA_TF_ROM_LIBRARY=ON \
  -DMGBA_DOT_HUNT_ACTION_TRACE=ON -DMGBA_TF_ROM_SRAM_LIBRARY=ON \
  -DMGBA_TF_ROM_SRAM_MENU_TEST=OFF build
