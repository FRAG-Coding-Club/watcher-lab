#!/bin/sh
# rename_syms.sh NM OBJCOPY IN.a OUT.a PREFIX: copy a static library with every global symbol it defines renamed
# PREFIX<name> (definitions and the library's own references to them). Used for esp_new_jpeg (CMakeLists.txt).
set -e
syms="$4.syms"
"$1" -g --defined-only "$3" | awk -v p="$5" 'NF==3 {print $3 " " p $3}' | sort -u > "$syms"
"$2" --redefine-syms "$syms" "$3" "$4"
