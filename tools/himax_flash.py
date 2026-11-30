#!/usr/bin/env python3
"""Flash the Watcher's Himax HX6538 (WiseEye2) over its own USB-serial port, with no extra packages.

Same bootloader dialogue as Himax's xmodem_send.py and SenseCraft's multi-model flow
(see watcher-lab/himax/face-fw/README.md), but:
  - no physical reset button is needed: the Watcher's ESP32 resets the Himax whenever it boots
    (BSP init), so this script reboots the ESP32 (esptool hard reset) while sending the bootloader key;
  - the ESP32 is then parked in its ROM download mode, so the lab firmware can't touch the Himax
    (e.g. someone opening a camera toy) while flash is being written;
  - XMODEM (128-byte blocks, CRC-16, 0x1A padding, like the python `xmodem` package) is built in.

  himax_flash.py --himax-port /dev/cu.wchusbserial...471 --esp-port /dev/cu.wchusbserial...473 --probe
  himax_flash.py ... --image fw.img --model scrfd.tflite:0x400000 --model facenet.tflite:0x510000

--probe enters the bootloader's X-Modem mode, parks and releases the ESP32, and backs out without writing.
The Himax bootloader prints at 921600 baud on the Watcher.
"""
import argparse
import os
import subprocess
import sys
import threading
import time

import serial

SOH, EOT, ACK, NAK, CAN, CRC_C, PAD = 0x01, 0x04, 0x06, 0x15, 0x18, 0x43, 0x1A
XMODEM_PROMPT = b"Send data using the xmodem protocol from your terminal"
REBOOT_PROMPT = b"Do you want to end file transmission and reboot system? (y)"
BANNER = b"1st BL Modem"


def log(*a):
    print(time.strftime("%H:%M:%S"), *a, flush=True)


def crc16(data: bytes) -> int:  # CRC-16/XMODEM: poly 0x1021, init 0
    crc = 0
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


class Himax:
    def __init__(self, port):
        self.s = serial.Serial()
        self.s.port, self.s.baudrate, self.s.timeout = port, 921600, 0.05
        self.s.dtr = self.s.rts = False
        self.s.open()
        self.seen = b""  # console text since the last clear (for prompt matching)

    def pump(self, secs):
        """Read for `secs`, echo console lines, keep the text."""
        end = time.time() + secs
        while time.time() < end:
            d = self.s.read(4096)
            if d:
                self.seen += d
                for line in d.replace(b"\r", b"").split(b"\n"):
                    if line.strip(b"\x00 C"):
                        log("  himax:", line.decode(errors="replace")[:160])

    def wait_for(self, needle, secs, spam=None):
        end = time.time() + secs
        while time.time() < end:
            if spam:
                self.s.write(spam)
            self.pump(0.02 if spam else 0.1)
            if needle in self.seen:
                return True
        return False

    def cmd(self, c):  # like send_at_command(): the key plus CR
        self.s.write(c.encode() + b"\r")

    def xmodem_send(self, data: bytes, what: str) -> bool:
        s = self.s
        # Receiver starts with 'C' (CRC mode) or NAK (checksum mode).
        use_crc = None
        end = time.time() + 60
        cans = 0
        while time.time() < end and use_crc is None:
            b = s.read(1)
            if not b:
                continue
            if b[0] == CRC_C:
                use_crc = True
            elif b[0] == NAK:
                use_crc = False
            elif b[0] == CAN:
                cans += 1
                if cans >= 2:
                    log(f"  {what}: receiver cancelled")
                    return False
        if use_crc is None:
            log(f"  {what}: receiver never asked for data")
            return False
        n = (len(data) + 127) // 128
        t0 = time.time()
        for i in range(n):
            block = data[i * 128:(i + 1) * 128].ljust(128, bytes([PAD]))
            seq = (i + 1) & 0xFF
            pkt = bytes([SOH, seq, 0xFF - seq]) + block
            pkt += crc16(block).to_bytes(2, "big") if use_crc else bytes([sum(block) & 0xFF])
            for attempt in range(16):
                s.write(pkt)
                reply = None
                wait_end = time.time() + 10
                while time.time() < wait_end:
                    b = s.read(1)
                    if b and b[0] in (ACK, NAK, CAN):
                        reply = b[0]
                        break
                if reply == ACK:
                    break
                if reply == CAN:
                    log(f"  {what}: receiver cancelled at block {i + 1}/{n}")
                    return False
            else:
                log(f"  {what}: block {i + 1}/{n} failed 16 times")
                return False
            if (i + 1) % 512 == 0 or i + 1 == n:
                log(f"  {what}: {i + 1}/{n} blocks ({(i + 1) * 100 // n}%, {time.time() - t0:.0f} s)")
        for attempt in range(16):
            s.write(bytes([EOT]))
            b = s.read(1)
            wait_end = time.time() + 5
            while not b and time.time() < wait_end:
                b = s.read(1)
            if b and b[0] == ACK:
                return True
        log(f"  {what}: no ACK for EOT")
        return False


def esptool(port, after):
    cmd = ["esptool.py", "-p", port, "--chip", "esp32s3", "-b", "115200", "--before", "default_reset",
           "--after", after, "--no-stub", "read_mac"]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        log("esptool failed:", (r.stdout + r.stderr)[-400:])
    return r.returncode == 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--himax-port", required=True)
    ap.add_argument("--esp-port", required=True)
    ap.add_argument("--probe", action="store_true", help="enter X-Modem mode and back out, write nothing")
    ap.add_argument("--image", help="firmware image for flash offset 0 (includes the bootloaders)")
    ap.add_argument("--model", action="append", default=[], help="FILE:ADDR, e.g. scrfd.tflite:0x400000")
    a = ap.parse_args()
    if not a.probe and not a.image:
        ap.error("--image is required (the bootloader takes models only after an image)")
    image = open(a.image, "rb").read() if a.image else b""
    models = []
    for m in a.model:
        f, addr = m.rsplit(":", 1)
        models.append((f, int(addr, 16), open(f, "rb").read()))

    hx = Himax(a.himax_port)
    # 1. Reboot the ESP32 (its BSP init resets the Himax) while sending the bootloader key every 20 ms.
    log("rebooting the ESP32 so it resets the Himax; sending the bootloader key ...")
    t = threading.Thread(target=esptool, args=(a.esp_port, "hard_reset"))
    t.start()
    ok = hx.wait_for(XMODEM_PROMPT, 25, spam=b"1")
    t.join()
    if not ok:
        log("FAILED: the Himax bootloader never offered X-Modem mode. Nothing was written.")
        return 1
    log("Himax bootloader is in X-Modem mode")
    # 2. Park the ESP32 in ROM download mode so the lab firmware can't reset or talk to the Himax.
    hx.pump(0.3)
    hx.seen = b""
    if not esptool(a.esp_port, "no_reset"):
        log("FAILED: could not park the ESP32. Nothing was written.")
        return 1
    hx.pump(2.0)
    if BANNER in hx.seen:
        log("FAILED: parking the ESP32 reset the Himax. Nothing was written.")
        return 1
    log("ESP32 parked in ROM download mode; Himax still waiting")

    if a.probe:
        hx.s.write(bytes([CAN] * 3))  # abort the transfer before it starts
        hx.pump(1.0)
        log("probe done: nothing written. Rebooting the ESP32 (it resets the Himax into its firmware).")
        esptool(a.esp_port, "hard_reset")
        hx.seen = b""
        hx.pump(4.0)
        log("Himax booted its firmware" if b"jump_addr" in hx.seen or b"INIT@STAT" in hx.seen else
            "WARNING: did not see the Himax firmware start; check with himax.info")
        return 0

    # 3. Same dialogue as xmodem_send.py: settle, flush, the key again, then the image.
    time.sleep(1)
    hx.s.reset_input_buffer()
    hx.cmd("1")
    log(f"sending image {a.image} ({len(image)} bytes) to offset 0")
    if not hx.xmodem_send(image, "image"):
        log("FAILED during the image. Do not reboot the Himax; rerun this script to retry the image.")
        return 2
    # 4. Each model: answer "n" (don't reboot), a 128-byte preamble with its address, "n" again, the model.
    for f, addr, data in models:
        for step, payload, what in (
            ("preamble", bytes([0xC0, 0x5A]) + addr.to_bytes(4, "little") + (0).to_bytes(4, "little")
             + bytes([0x5A, 0xC0]) + bytes([0xFF] * 116), f"preamble 0x{addr:06X}"),
            ("model", data, f"{os.path.basename(f)} -> 0x{addr:06X}"),
        ):
            hx.seen = b""
            if not hx.wait_for(REBOOT_PROMPT, 30):
                log(f"FAILED: no reboot prompt before the {step}. The image is written; models are not complete.")
                return 3
            time.sleep(1)
            hx.s.reset_input_buffer()
            hx.cmd("n")
            log(f"sending {what} ({len(payload)} bytes)")
            if not hx.xmodem_send(payload, what):
                log(f"FAILED during {what}.")
                return 3
    # 5. Reboot the Himax into the new firmware, then let the ESP32 boot again.
    hx.seen = b""
    if hx.wait_for(REBOOT_PROMPT, 30):
        time.sleep(1)
        hx.s.reset_input_buffer()
        hx.cmd("y")
        hx.pump(3.0)
    log("all written; rebooting the ESP32 (which resets the Himax)")
    esptool(a.esp_port, "hard_reset")
    hx.seen = b""
    hx.pump(5.0)
    log("Himax booted its firmware" if b"INIT@STAT" in hx.seen or b"jump_addr" in hx.seen else
        "WARNING: did not see the Himax firmware start; check with himax.info")
    return 0


if __name__ == "__main__":
    sys.exit(main())
