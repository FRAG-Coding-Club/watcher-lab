#!/usr/bin/env bash
# Build the browser emulator: Seeed's LVGL 8.4 + watcher-lab/ui compiled to WebAssembly.
# LVGL settings are taken from the hardware firmware build (run `tools/lab.sh build hw` first).
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
LAB="$(dirname "$HERE")"
EMU="$LAB/emulator"
LVGL="$LAB/../SenseCAP-Watcher-Firmware/components/lvgl"
CJSON="$HOME/esp/esp-idf-v5.5/components/json/cJSON"
HW_SDKCONFIG="$HOME/esp/watcher-lab-build/hw/config/sdkconfig.h"
OBJ="$EMU/build"
mkdir -p "$EMU/gen" "$OBJ/lvgl"

[[ -f "$HW_SDKCONFIG" ]] || { echo "Missing $HW_SDKCONFIG: run tools/lab.sh build hw first" >&2; exit 1; }
{ echo "/* Generated from the hardware build's sdkconfig.h: do not edit. */"; grep -E '^#define CONFIG_LV_' "$HW_SDKCONFIG"; } > "$EMU/gen/device_lv_config.h"

CFLAGS=(-O2 -DLV_CONF_KCONFIG_EXTERNAL_INCLUDE='"emu_lvgl_config.h"' -DLV_CONF_SKIP -I"$EMU" -I"$LVGL" -I"$LVGL/src" -I"$CJSON" -I"$LAB/ui")

# LVGL: compile once, then only when the generated config changes.
STAMP="$OBJ/lvgl/.config"
if [[ ! -f "$OBJ/liblvgl.a" ]] || ! cmp -s "$EMU/gen/device_lv_config.h" "$STAMP"; then
  echo "Compiling LVGL for WebAssembly..."
  rm -f "$OBJ"/lvgl/*.o
  i=0
  while IFS= read -r -d '' src; do
    i=$((i + 1))
    emcc "${CFLAGS[@]}" -c "$src" -o "$OBJ/lvgl/$i.o" &
    (( i % 8 == 0 )) && wait
  done < <(find "$LVGL/src" -name '*.c' -print0)
  wait
  emar rcs "$OBJ/liblvgl.a" "$OBJ"/lvgl/*.o
  cp "$EMU/gen/device_lv_config.h" "$STAMP"
fi

echo "Linking emulator..."
emcc "${CFLAGS[@]}" "$EMU/emu_main.c" "$EMU/emu_port.c" "$LAB/ui/ui.c" "$CJSON/cJSON.c" "$OBJ/liblvgl.a" \
  -o "$EMU/web/watcher_emu.js" \
  -sMODULARIZE=1 -sEXPORT_NAME=WatcherEmu -sALLOW_MEMORY_GROWTH=1 -sENVIRONMENT=web \
  -sEXPORTED_FUNCTIONS=_main,_malloc,_free,_emu_framebuffer,_emu_take_dirty,_emu_touch,_emu_key,_emu_on_line,_emu_backend_up,_emu_cam_buffer,_emu_cam_show,_emu_sense,_emu_theme,_emu_theme_count,_emu_theme_key,_emu_theme_name,_emu_theme_blurb \
  -sEXPORTED_RUNTIME_METHODS=ccall,cwrap,UTF8ToString,stringToUTF8,lengthBytesUTF8,HEAPU8,HEAPU16,HEAPU32
ls -la "$EMU/web/watcher_emu.js" "$EMU/web/watcher_emu.wasm"
