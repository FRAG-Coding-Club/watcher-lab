# Face-ID firmware for the Watcher's HX6538

**The image and models named here aren't in this repository.** The model weights are for non-commercial research only. The table below says where each part comes from; `SHA256SUMS` lists the checksums of the files used here. Put your own copies in this folder.

`sscma_face_watcher.img` is the stock SSCMA AT firmware with a face mode added. The ESP32 talks to it exactly as before over SPI. `AT+FACE=1` then makes each `AT+INVOKE` result carry `data.faces[0] = {box, score, quality, landmarks[5], embedding[128]}`, the single best face per frame. Face detection (SCRFD-500M) and the 128-d embedding (MobileFaceNet) both run on the Ethos-U55 NPU. The ESP32 only stores enrolled embeddings and does cosine matching (`firmware/main/face_db.c`; tests `face.enroll`, `face.id`, `face.db`).

**Status: flashed 2026-11-20 and running.** The Himax boots "SSCMA Face Recognition Edition" (build Nov 16 2026). `AT+FACE=1` answers `{"face_mode": true}`. Face mode then runs at about 15 frames/s, with a 128-number embedding per face (score 65–66 on a face seen at an angle). Enrolment and recognition work on-device: after enrolling, `face.id` recognised all 161 faces it saw in 20 s (~12 fps, mean cosine 0.48 against a 0.30 threshold). Not tried yet: a second person, to check that strangers come out "unknown".

## Provenance (built 2026-11-16)

| What | Source |
|---|---|
| Firmware source | Unofficial community fork [suharvest/sscma-example-we2](https://github.com/suharvest/sscma-example-we2), branch `feature/face-embedding`, commit `fbdbc727876012aee89f2dade066d9d955d0df5d`, app `sscma_face`, `TARGET=SENSECAP_WATCHER` |
| SSCMA-Micro | the fork's submodule pin `acd702c2d659010babb75f38b6067d5839d8c1fe` (suharvest/SSCMA-Micro) |
| Toolchain | Arm GNU 13.2.rel1, darwin-arm64 (`~/esp/himax/`), GNU make 4 (`gmake`) |
| Image tool | `we2_local_image_gen_macOS_arm64`, byte-identical (git blob `33725fa5…`) to the copies in Seeed-Studio/sscma-example-we2 and HimaxWiseEyePlus/Seeed_Grove_Vision_AI_Module_V2 |
| Models | `scrfd_500m_kps_int8_vela.tflite`, `model_128d.int8_vela.tflite`, byte-identical to [Seeed-Solution/grove-vision-face-embedding](https://github.com/Seeed-Solution/grove-vision-face-embedding) |

Checksums: `SHA256SUMS`.

- **Size:** the app is 428 KB of code; the image is 602 KB (stock is 549 KB, and the limit is 1 MB).
- **Licences:**
  - Firmware code: MIT (sscma-example-we2) / Apache-2.0 (SSCMA-Micro).
  - **Model weights: non-commercial research only.** They derive from InsightFace.
  - Biometric-privacy law applies to storing face embeddings.

To rebuild:

```bash
cd ~/esp/himax/sscma-example-we2/EPII_CM55M_APP_S && gmake -j16 TARGET=SENSECAP_WATCHER GNU_TOOLPATH=$HOME/esp/himax/arm-gnu-toolchain-13.2.Rel1-darwin-arm64-arm-none-eabi/bin
```

Then copy the ELF into `we2_image_gen_local/input_case1_secboot/` and run `./we2_local_image_gen_macOS_arm64 project_case1_blp_wlcsp.json`.

## Flashing (done 2026-11-20 with `tools/himax_flash.py`)

```bash
tools/himax_flash.py --himax-port /dev/cu.wchusbserial…471 --esp-port /dev/cu.wchusbserial…473 \
  --image himax/face-fw/sscma_face_watcher.img \
  --model himax/face-fw/scrfd_500m_kps_int8_vela.tflite:0x400000 \
  --model himax/face-fw/model_128d.int8_vela.tflite:0x510000
```

It runs from the repo root (`watcher-lab/`); `--probe` does every step except writing. It needs only pyserial and esptool, no `python-sscma` or `xmodem` package.

**How it gets into the bootloader without a reset button:**
- The Himax resets whenever the ESP32 boots (BSP init), and again when a Himax test first starts it.
- Its first-stage bootloader (2.12) prints "Please input any key to enter X-Modem mode in 100 ms" at 921600 baud on its own USB-serial port (the CH342's other channel).
- So the script reboots the ESP32 with esptool while it sends "1" every 20 ms.
- The second-stage bootloader (2.03) offers "[1] Xmodem download and burn FW image".
- The script then parks the ESP32 in ROM download mode, so nothing on the ESP32 side can touch the Himax during the write. It checks that parking did not reset the Himax.
- The rest of the dialogue is the same as Himax's `xmodem_send.py`: XMODEM-CRC with 128-byte blocks; then for each model "n", a 12-byte address preamble, "n", the model; then "y" to reboot.
- Image 588 KB, SCRFD 648 KB, MobileFaceNet 1020 KB: about 2 minutes in all.

**Image slots:**
- Before the flash, the second-stage bootloader reported "slot_header invalid, slot flash_offset 0x00000000", then booted the stock app from 0x0.
- It burns new images into the slot at 0x100000 (1 MB max) and now boots from there. The bootloaders themselves were not rewritten.
- Whether the stock image at 0x0 still boots if slot 0x100000 is invalidated is untested.

**What it overwrote:**
- Model 1 (person, 0x400000) is now SCRFD.
- MobileFaceNet (0x510000 to 0x60F010) runs over the start of model 2 (pet, 0x600000). The chip now lists slot 2 at 0x510000, with its stale "Pet Detection" name.
- Gesture (3, 0x800000) and Person (4, 0xA00000) are intact. The lab's toys now use model 4.

## Second Watcher (flashed 2026-12-01)

A second Watcher, shipped with ESP32 factory firmware 1.1.5 and Himax firmware 2024.08.16, got the same image and models.

- **Before:** `--probe` gave the same result as on the first Watcher: bootloaders 2.12 and 2.03, "slot_header invalid", and an image slot at 0x100000. `himax.caps` listed the same four model addresses.
- **Flash:** about 1 min 25 s from the bootloader key to the reboot into the new firmware. It then booted "SSCMA Face Recognition Edition" from 0x100000, and the bootloader versions hadn't changed. `nvsfactory` on the ESP32 still matched its backup.
- **After:** the chip reports firmware 2026.11.16. `himax.camera` got 14.5 fps from the chip, and home sensing detected faces at 12.3 fps. `face.enroll` works too (5 captures). Home sensing then matched that profile (51 results in 73 s). How accurate that is hasn't been measured. That profile has since been deleted, so nobody is enrolled.
- **`himax.invoke` failed at first** with "AT+INVOKE failed". It runs whichever model is selected, and this chip still had model 1 selected (it was person, and is now SCRFD, which needs face mode). `himax.camera` selects model 4 itself. After it ran, `himax.invoke` passed at 14.7 inferences/s. `himax.invoke` itself hasn't been changed.
- **USB:** the Watcher dropped out while it was on a USB hub, during its ESP32 backup. For this flash it was plugged straight into the Mac.

## Risks

- **Bootloader:** written before the flash, this risk turned out smaller. The second-stage bootloader burned the image into its slot at 0x100000, not at offset 0, and both bootloaders still print the same versions (1st 2.12, 2nd 2.03). An interrupted write should leave the X-Modem menu reachable, because it runs before the app. A crashing *app* stays recoverable for the same reason.
- **Watchdog:** loading MobileFaceNet takes more than 6 s. The fork disables the 3 s watchdog around it.
- **Seeed's position:** they advise against modifying the Himax firmware.

## Restoring stock

```bash
tools/himax_flash.py --himax-port /dev/cu.wchusbserial…471 --esp-port /dev/cu.wchusbserial…473 \
  --image ../OSHW-SenseCAP-Watcher/Firmware/Himax/himax_firmware_20240816.img \
  --model ../SenseCAP-Watcher-Firmware/examples/sscma_client_ota/model/person.tflite:0x400000 \
  --model ../SenseCAP-Watcher-Firmware/examples/sscma_client_ota/model/pet.tflite:0x600000
```

Both files are in this checkout. Gesture (0x800000) and model 4 (0xA00000) were never touched, so they don't need rewriting.
