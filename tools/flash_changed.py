"""Flash only the images that changed, over one connection, then prove nvsfactory is intact.

  python tools/flash_changed.py --port PORT --build ~/esp/watcher-lab-build/hw --nvs-backup backups/<MAC>/nvsfactory.bin [--all]
         [--doom-wad ~/esp/watcher-lab-assets/doom1.wad]

- The chip computes the MD5 of each big image's flash region (SPI_FLASH_MD5, supported by the ROM
  loader). Matching images are skipped, so there's no stale "what did I flash last time" record to trust.
  The bootloader and partition table are tiny and always written (esptool also patches the
  bootloader header, so its file MD5 wouldn't match anyway).
- nvsfactory is checked by MD5 against the backup instead of being read back (~0.1 s instead of ~8 s).
- Transport, chosen from the port name (override with WATCHER_FLASH_MODE=rom|stub):
  - /dev/cu.wchusbserial*: WCH's own driver. The normal esptool stub works, fast.
  - anything else (/dev/cu.usbmodem*, macOS's built-in driver): the CH342 bridge corrupts host->device
    packets over ~256 bytes, so use the ROM loader with 256-byte blocks. The ROM loader can't address
    past 16 MB (it wraps to 0x0); every lab image ends below 0xD90000.
- --doom-wad: also write DOOM's IWAD (toy.doom) raw at the "doomwad" partition, whose offset comes from the
  built partition table. It sits at 16 MB, so it needs the stub (WCH's driver); in ROM mode the script refuses
  before connecting. Like the big images it is skipped when the flash MD5 already matches (even with --all).
- If the chip is already in download mode (lab.sh left it there after read_mac at 115200), connect
  without a reset: on this bridge every reset makes the USB ports drop out for a few seconds.
"""
import argparse
import hashlib
import os
import sys
import time
from pathlib import Path

import esptool
from esptool.cmds import detect_chip
from esptool.loader import ESPLoader

ap = argparse.ArgumentParser()
ap.add_argument("--port", required=True)
ap.add_argument("--build", required=True, help="IDF build dir containing flash_args")
ap.add_argument("--nvs-backup", required=True)
ap.add_argument("--all", action="store_true", help="write every image even if unchanged")
ap.add_argument("--doom-wad", help="also write this IWAD at the doomwad partition (stub mode only)")
a = ap.parse_args()

mode = os.environ.get("WATCHER_FLASH_MODE") or ("stub" if "wchusbserial" in a.port else "rom")
def all_subclasses(c):
    for s in c.__subclasses__():
        yield s
        yield from all_subclasses(s)


if mode == "rom":
    for cls in [ESPLoader, *all_subclasses(ESPLoader)]:
        if cls is ESPLoader or "FLASH_WRITE_SIZE" in cls.__dict__:
            cls.FLASH_WRITE_SIZE = 0x100
    ESPLoader.ESP_RAM_BLOCK = 0x100

build = Path(a.build).expanduser()
lines = (build / "flash_args").read_text().split("\n")
opts = lines[0].split()  # --flash_mode dio --flash_freq 80m --flash_size 32MB
images = [(int(l.split()[0], 0), build / l.split()[1]) for l in lines[1:] if l.strip()]
# The ROM loader wraps addresses at 16 MB (an erase there once wiped 0x0-16 MB, nvsfactory included).
# The stub addresses all 32 MB, so the limit applies to ROM mode only.
if mode == "rom":
    for addr, f in images:
        if addr + f.stat().st_size > 0x1000000:
            sys.exit(f"{f.name} at 0x{addr:x} reaches past 16 MB: refusing (ROM loader address wrap)")


def partition(label):
    """((offset, size) or None, {name: (offset, size)}) from the built table (32-byte entries, magic 0xAA50)."""
    table = (build / "partition_table" / "partition-table.bin").read_bytes()
    parts = {}
    for i in range(0, len(table) - 31, 32):
        e = table[i:i + 32]
        if e[:2] != b"\xaa\x50":
            continue
        name = e[12:28].split(b"\0")[0].decode()
        parts[name] = (int.from_bytes(e[4:8], "little"), int.from_bytes(e[8:12], "little"))
    return parts.get(label), parts


wad = None  # (addr, path)
if a.doom_wad:
    if mode == "rom":
        sys.exit("--doom: the doomwad partition sits at 16 MB, which the ROM loader can't address (it wraps to 0x0).\n"
                 "Use WCH's driver (/dev/cu.wchusbserial* port; see README.md, Flashing) or WATCHER_FLASH_MODE=stub.")
    wad_path = Path(a.doom_wad).expanduser()
    wad_data = wad_path.read_bytes()
    if wad_data[:4] != b"IWAD":
        sys.exit(f"{wad_path} is not an IWAD")
    entry, parts = partition("doomwad")
    if entry is None:
        sys.exit("No doomwad partition in the built partition table (rebuild: tools/lab.sh build hw)")
    wad_addr, wad_size = entry
    others_end = max(o + n for name, (o, n) in parts.items() if name != "doomwad")
    if wad_addr < others_end or wad_addr % 0x1000 or len(wad_data) > wad_size or wad_addr + wad_size > 32 * 1024 * 1024:
        sys.exit(f"doomwad partition 0x{wad_addr:x}+0x{wad_size:x} looks wrong for a {len(wad_data)}-byte WAD: refusing")
    md5 = hashlib.md5(wad_data).hexdigest()
    known = "f0cefca49926d00903cf57551d901abe"
    print(f"DOOM WAD {wad_path.name}: {len(wad_data)} bytes, MD5 {md5}"
          f"{' (shareware v1.9)' if md5 == known else ' (NOT the shareware v1.9 WAD)'} -> 0x{wad_addr:x}")
    wad = (wad_addr, wad_path)

t0 = time.time()


def wait_port():
    for _ in range(30):
        if os.path.exists(a.port):
            return
        time.sleep(0.5)


esp = None
for connect_mode in ("no_reset", "default_reset"):
    wait_port()
    try:
        esp = detect_chip(a.port, 115200, connect_mode, connect_attempts=2 if connect_mode == "no_reset" else 7)
        break
    except Exception as e:  # noqa: BLE001 - try a reset next
        print(f"connect ({connect_mode}) failed: {e}")
        time.sleep(1)
if esp is None:
    sys.exit("Could not connect to the ESP32-S3")
if mode == "stub":
    esp = esp.run_stub()
esp.change_baud(2000000)
if not esp.IS_STUB:
    esp.flash_spi_attach(0)
esp.flash_set_parameters(32 * 1024 * 1024 if esp.IS_STUB else 16 * 1024 * 1024)
print(f"Connected ({mode} loader, {time.time() - t0:.1f} s)")

nvs = Path(a.nvs_backup).read_bytes()
nvs_md5 = hashlib.md5(nvs).hexdigest()
if esp.flash_md5sum(0x9000, len(nvs)) != nvs_md5:
    sys.exit("nvsfactory on the chip does NOT match the backup. Not flashing. Investigate before doing anything else.")

todo = []
for addr, f in images:
    data = f.read_bytes()
    if a.all or len(data) < 64 * 1024:
        todo.append((addr, f, "small, always written" if not a.all else "--all"))
        continue
    same = esp.flash_md5sum(addr, len(data)) == hashlib.md5(data).hexdigest()
    print(f"  {f.name:24} 0x{addr:06x} {len(data) // 1024:5d} KB  {'unchanged, skipped' if same else 'changed'}")
    if not same:
        todo.append((addr, f, "changed"))
if wad:
    # Compared even with --all: rewriting 4 MB for nothing takes about a minute.
    addr, f = wad
    data = f.read_bytes()
    same = esp.flash_md5sum(addr, len(data)) == hashlib.md5(data).hexdigest()
    print(f"  {f.name:24} 0x{addr:06x} {len(data) // 1024:5d} KB  {'unchanged, skipped' if same else 'changed'}")
    if not same:
        todo.append((addr, f, "changed"))

# Stay in whichever loader we're in: plain "no_reset" exits the stub back to the ROM loader, after which
# the nvsfactory check below can't talk to the chip ("Invalid head of packet", seen 2026-11-19).
argv = ["--chip", "esp32s3", "-p", a.port, "-b", "2000000", "--before", "no_reset",
        "--after", "no_reset_stub" if esp.IS_STUB else "no_reset",
        "--no-stub", "write_flash", *opts]
for addr, f, _ in todo:
    argv += [hex(addr), str(f)]
esptool.main(argv, esp=esp)

ok = esp.flash_md5sum(0x9000, len(nvs)) == nvs_md5
print("nvsfactory verified intact (MD5 matches backup)." if ok else "WARNING: nvsfactory changed! Restore it from the backup.")
# Release DTR first: it drives the boot pin (IO0). Opening the port without a reset leaves it asserted,
# and a reset with IO0 low boots straight back into the ROM loader (seen 2026-11-19: device went silent).
# Reset into the app ourselves: DTR (boot pin IO0) released, then pulse RTS (EN). esptool's hard_reset left
# the chip in the ROM loader on both drivers here (2026-11-19); this exact sequence boots the app.
port = esp._port
port.dtr = False
port.rts = False
time.sleep(0.05)
port.rts = True
time.sleep(0.12)
port.rts = False
port.dtr = False
print(f"Done in {time.time() - t0:.1f} s ({len(todo)} of {len(images) + (1 if wad else 0)} images written).")
sys.exit(0 if ok else 1)
