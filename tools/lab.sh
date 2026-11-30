#!/usr/bin/env bash
# Watcher Lab helper.
#   tools/lab.sh build hw|qemu     build firmware
#   tools/lab.sh qemu              build the QEMU variant and run it (serial on tcp://localhost:5555)
#   tools/lab.sh flash PORT [--clean] [--full-backup] [--all] [--doom]  flash real hardware (only changed images; backs up + re-verifies nvsfactory)
#                                  --doom also writes DOOM1.WAD for toy.doom (needs WCH's driver: a wchusbserial port)
#   tools/lab.sh console [args]    start the dashboard bridge (see tools/bridge.py --help)
#   tools/lab.sh emulator [--to X] build the browser emulator and serve it (default backend: sim)
#
# Build output goes to ~/esp/watcher-lab-build/<variant>: ESP-IDF's link step can't cope with
# the space in "SenseCAP Watcher", so build directories live outside the project.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
LAB="$(dirname "$HERE")"
FW="$LAB/firmware"
OUT="$HOME/esp/watcher-lab-build"
VENV_PY="$HERE/.venv/bin/python"

idf_env() {
  # shellcheck disable=SC1091
  source "$HERE/idf-env.sh"
}

build() {
  local variant="$1" defaults="sdkconfig.defaults"
  [[ "$variant" == "qemu" ]] && defaults="sdkconfig.defaults;sdkconfig.defaults.qemu"
  local B="$OUT/$variant"
  idf_env
  cd "$FW"
  # sdkconfig.defaults* only apply when generating a new sdkconfig. Regenerate whenever they change
  # (e.g. a different set of wake-word models), at the cost of any manual menuconfig edits.
  if [[ -f "$B/sdkconfig" && ( "$FW/sdkconfig.defaults" -nt "$B/sdkconfig" || "$FW/sdkconfig.defaults.qemu" -nt "$B/sdkconfig" ) ]]; then
    echo "sdkconfig.defaults changed: regenerating $B/sdkconfig"
    rm -f "$B/sdkconfig"
  fi
  if [[ ! -f "$B/sdkconfig" ]]; then
    idf.py -B "$B" -D SDKCONFIG="$B/sdkconfig" -D SDKCONFIG_DEFAULTS="$defaults" set-target esp32s3
  fi
  idf.py -B "$B" -D SDKCONFIG="$B/sdkconfig" -D SDKCONFIG_DEFAULTS="$defaults" build
}

case "${1:-}" in
  build)
    build "${2:?hw or qemu}"
    ;;
  qemu)
    build qemu
    B="$OUT/qemu"
    (cd "$B" && esptool.py --chip esp32s3 merge_bin --fill-flash-size 16MB -o flash_qemu.bin @flash_args >/dev/null)
    echo "QEMU serial on tcp://localhost:5555 (waits for a client). Ctrl+C to quit."
    # -m 4M: quad-SPI PSRAM for WakeNet (QEMU doesn't model the Watcher's 8 MB octal PSRAM).
    # thread=single: with one host thread per emulated core, FreeRTOS spinlocks occasionally broke
    # (assert lock->count == 0 under serial load), which points at non-atomic S32C1I emulation.
    exec qemu-system-xtensa -nographic -machine esp32s3 -m 4M -accel tcg,thread=single \
      -drive file="$B/flash_qemu.bin",if=mtd,format=raw \
      -serial tcp::5555,server -monitor none
    ;;
  flash)
    # tools/lab.sh flash PORT [--clean] [--full-backup] [--all] [--doom]
    # Measured on the Watcher, 2026-11-19 (macOS built-in driver, CH342 "USB Dual_Serial" bridge):
    #  - Host->device packets over ~256 bytes arrive corrupted. esptool's stub upload (6 KB) and ROM-loader
    #    data blocks (1 KB) fail ("Checksum error" / "format of the received message is invalid").
    #    tools/esptool_smallblocks.py sends 256-byte blocks, and the chip's hash check passes.
    #  - So we use the ESP32-S3 ROM loader (--no-stub) at 2 Mbaud. 921600 fails on this bridge.
    #  - DANGER: the ROM loader uses 24-bit flash addresses. Anything at or above 16 MB WRAPS to 0x0.
    #    An erase of 0x3B000..32 MB wiped 0x0..16 MB, nvsfactory included (it was restored from backup).
    #    Never touch >= 0x1000000 through the ROM loader. All lab partitions end below 0xD90000, except
    #    "doomwad" at 0x1000000, which only --doom writes and only through the stub (WCH's driver).
    # --clean: blank 0x3B000..0x1000000 (after nvsfactory, below the 16 MB wrap) before writing the lab.
    # --full-backup: also save the low 16 MB first (~10 min; the ROM loader can't read above 16 MB). Optional: Seeed publishes the stock images
    # (OSHW repo Firmware/), but NOT nvsfactory, which is unique per device, so that is always backed up.
    # --doom: also write the shareware DOOM1.WAD (toy.doom) raw into the "doomwad" partition at 16 MB
    # (WATCHER_DOOM_WAD overrides the path). Skipped when the flash MD5 already matches. 16 MB and up is out of
    # the ROM loader's reach, so this needs the esptool stub, i.e. WCH's driver (/dev/cu.wchusbserial*).
    PORT="${2:?serial port, e.g. /dev/cu.usbmodemXXXX (the ESP32-S3 one; the other is the Himax)}"
    CLEAN=""; FULL=""; ALL=""; DOOM_WAD=""
    for opt in "${@:3}"; do
      case "$opt" in
        --clean) CLEAN=1; ALL=1 ;; --full-backup) FULL=1 ;; --all) ALL=1 ;;
        --doom) DOOM_WAD="${WATCHER_DOOM_WAD:-$HOME/esp/watcher-lab-assets/doom1.wad}" ;;
        *) echo "unknown option $opt" >&2; exit 1 ;;
      esac
    done
    if [[ -n "$DOOM_WAD" ]]; then
      [[ -s "$DOOM_WAD" ]] || { echo "--doom: $DOOM_WAD not found" >&2; exit 1; }
      # Same choice as flash_changed.py: refuse before touching the device if this would be the ROM loader.
      if [[ "${WATCHER_FLASH_MODE:-}" != "stub" && ( "$PORT" != *wchusbserial* || "${WATCHER_FLASH_MODE:-}" == "rom" ) ]]; then
        echo "--doom writes at 16 MB, which the ROM loader can't address. Use WCH's driver (a /dev/cu.wchusbserial* port)." >&2
        exit 1
      fi
    fi
    build hw
    ESPT=(env BLOCK=0x100 "$(command -v python)" "$HERE/esptool_smallblocks.py" -p "$PORT" --chip esp32s3 -b 2000000 --before default_reset --no-stub)
    # At 115200 and --after no_reset, the chip stays in download mode at the ROM's default baud, so
    # flash_changed.py can connect without another reset (each reset drops the USB ports for seconds).
    MAC="$(esptool.py -p "$PORT" --chip esp32s3 -b 115200 --before default_reset --after no_reset --no-stub read_mac 2>/dev/null | awk '/^MAC:/{print $2; exit}' | tr -d ':')"
    if [[ -z "$MAC" ]]; then
      echo "Could not read the chip's MAC on $PORT (wrong port? try the other usbmodem device)." >&2
      exit 1
    fi
    BK="$LAB/backups/$MAC"
    mkdir -p "$BK"
    # First flash of this device: keep its identity partition (read twice and compared) AND a full
    # image of whatever firmware it shipped with. The full read takes ~20 min through the ROM loader.
    if [[ ! -s "$BK/nvsfactory.bin" ]]; then
      echo "Backing up nvsfactory (twice) to $BK/ ..."
      "${ESPT[@]}" --after no_reset read_flash 0x9000 204800 "$BK/nvsfactory.bin"
      "${ESPT[@]}" --after no_reset read_flash 0x9000 204800 "$BK/nvsfactory.check.bin"
      cmp "$BK/nvsfactory.bin" "$BK/nvsfactory.check.bin" || { echo "ERROR: nvsfactory reads differ. Not flashing." >&2; rm -f "$BK/nvsfactory.bin"; exit 1; }
      rm -f "$BK/nvsfactory.check.bin"
      chmod 600 "$BK/nvsfactory.bin"
    fi
    if [[ -n "$FULL" && ! -s "$BK/flash_low16MB.bin" ]]; then
      echo "Backing up the low 16 MB of flash to $BK/ (~10 min) ..."
      "${ESPT[@]}" --after no_reset read_flash 0x0 0x1000000 "$BK/flash_low16MB.bin"
    fi
    for name in nvsfactory.bin $([[ -s "$BK/flash_low16MB.bin" ]] && echo flash_low16MB.bin); do
      # A backup that is all 0xFF means the read failed or the area is empty: stop before overwriting.
      if [[ "$(LC_ALL=C tr -d '\377' < "$BK/$name" | head -c 16 | wc -c | tr -d ' ')" == "0" ]]; then
        echo "ERROR: $BK/$name is blank (all 0xFF). Not flashing. Delete it and retry." >&2
        exit 1
      fi
    done
    # The full image must contain exactly the nvsfactory bytes read on their own.
    if [[ -s "$BK/flash_low16MB.bin" ]]; then
      cmp <(dd if="$BK/flash_low16MB.bin" bs=4096 skip=9 count=50 2>/dev/null) "$BK/nvsfactory.bin" \
        || { echo "ERROR: full backup and nvsfactory backup disagree. Not flashing." >&2; exit 1; }
    fi
    echo "Backups OK in $BK"
    cd "$OUT/hw"
    if [[ -n "$CLEAN" ]]; then
      BLANK="$OUT/hw/blank_after_nvsfactory.bin"
      python3 -c "import sys; sys.stdout.buffer.write(b'\xff' * (0x1000000 - 0x3B000))" > "$BLANK"
      echo "Blanking 0x3B000..0x1000000 (after nvsfactory, below the ROM loader's 16 MB wrap) ..."
      "${ESPT[@]}" --after no_reset write_flash --flash_mode dio --flash_size 32MB 0x3B000 "$BLANK"
    fi
    # Writes only the images whose flash MD5 differs, then checks nvsfactory's MD5 against the backup.
    # Fast path when WCH's driver is installed (/dev/cu.wchusbserial*), see README.md (Flashing).
    python "$HERE/flash_changed.py" --port "$PORT" --build "$OUT/hw" --nvs-backup "$BK/nvsfactory.bin" ${ALL:+--all} \
      ${DOOM_WAD:+--doom-wad "$DOOM_WAD"}
    ;;
  console)
    shift
    exec "$VENV_PY" "$HERE/bridge.py" "$@"
    ;;
  emulator)
    shift
    [[ -f "$OUT/hw/config/sdkconfig.h" ]] || build hw
    "$HERE/build_emulator.sh"
    echo "Open http://localhost:8800/emulator/"
    if [[ $# -eq 0 ]]; then set -- --to sim; fi
    exec "$VENV_PY" "$HERE/bridge.py" "$@"
    ;;
  *)
    sed -n '2,10p' "$0"
    exit 1
    ;;
esac
