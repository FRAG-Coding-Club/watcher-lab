"""esptool with small flash-write blocks, for USB bridges that corrupt large host->device packets.

The Watcher's CH342 bridge, on macOS's built-in driver, mangles esptool's 1 KB ROM-loader data blocks
("Failed to write to target Flash after seq 0 ... format of the received message is invalid") and its
6 KB stub upload, while small packets get through. Usage: same as esptool.py, plus env BLOCK=0x100.
"""
import os
import sys

import esptool
from esptool.loader import ESPLoader

size = int(os.environ.get("BLOCK", "0x100"), 0)
ESPLoader.FLASH_WRITE_SIZE = size
ESPLoader.ESP_RAM_BLOCK = size
for cls in ESPLoader.__subclasses__():
    for c in [cls] + cls.__subclasses__():
        if "FLASH_WRITE_SIZE" in c.__dict__:
            c.FLASH_WRITE_SIZE = size
sys.exit(esptool._main())
