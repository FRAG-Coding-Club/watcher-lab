# HX6538 model estimates (offline, Vela)

The models and `himax_vela.ini` aren't in this repository. Put your own copies in `himax/models/`.

Generated 2026-11-16 with `himax/.venv/bin/python himax/vela_bench.py` (ethos-u-vela 5.2.0).

- **NPU config:** Ethos-U55 with 64 MACs/cycle at 400 MHz. Both figures come from the HX6538 datasheet in `OSHW-SenseCAP-Watcher/Hardware/`. `ethos-u55-64` is also the accelerator config Himax uses in its WE2 guides.
- **Memory config:** Himax's own `himax_vela.ini`, from [HimaxWiseEyePlus/ML_FVP_EVALUATION](https://github.com/HimaxWiseEyePlus/ML_FVP_EVALUATION). Weights are read from off-chip flash; the tensor arena is in SRAM.

| Model | Role | NPU est. latency | Est. inferences/s | SRAM (arena) | Flash (weights) | MACs | Operators |
|---|---|---|---|---|---|---|---|
| `person_detect_int8.tflite` | Person present? (Himax reference model, 96×96 grey) | 2.90 ms | 344 | 73 KiB | 229 KiB | 7.2 M | 57 NPU / 0 CPU |
| `scrfd_500m_kps_int8.tflite` | Face detection + 5 landmarks (face-ID stage 1) | 9.45 ms | 106 | 201 KiB | 633 KiB | 45.9 M | 69 NPU / 0 CPU |
| `mobilefacenet_128d_int8.tflite` | 128-d face embedding (face-ID stage 2) | 29.72 ms | 34 | 597 KiB | 1008 KiB | 221.0 M | 129 NPU / 0 CPU |

## How far to trust these

- **They're Vela's static performance model, not measurements.** They cover NPU cycles and memory traffic only. They leave out:
  - camera capture and image preprocessing on the Cortex-M55
  - decoding detection output (anchors, NMS)
  - JPEG encoding
  - the SPI hop to the ESP32-S3

  Expect real end-to-end latency to be noticeably higher. On hardware, `himax.invoke` reports the chip's own preprocess/inference/postprocess split, so you can compare.
- **Every operator maps to the NPU**, with no CPU fallback. That's the best case for Vela's estimate being close.
- **SCRFD + MobileFaceNet together come to ~39 ms here.** Seeed's [grove-vision-face-embedding](https://github.com/Seeed-Solution/grove-vision-face-embedding) README reports 24.2 ms per frame for the same pair. They may have measured with a different clock or memory setup, or a different pipeline (for example, embedding only some frames). Not reconciled yet.
- **Licence:** Seeed's face models come from InsightFace weights, which are for non-commercial use only.

## What this means for face ID

The stock Watcher Himax firmware (SSCMA) can run detection models, but it has no embedding/recognition model type. There are two ways to get identity:

| | A: all on the HX6538 | B: detect on HX6538, recognise on ESP32-S3 |
|---|---|---|
| Pipeline | SCRFD → align → MobileFaceNet on the NPU; only the 128-d vector crosses SPI | Stock face detection on the Himax; JPEG crop to the ESP32; ESP-DL `MFN_S8_V1` on the S3 |
| Est. latency | ~40 ms NPU (this table) + M55 pre/post | ~252 ms for MFN alone on the S3 ([Espressif's published figure](https://github.com/espressif/esp-dl/tree/master/models)) + JPEG transfer/decode |
| Effort | Custom Himax firmware (Seeed's sscma-example-we2 or grove-vision-face-embedding), flashed over the Watcher's second serial port | Stays on stock Himax firmware; lab firmware adds esp-dl |
| Risk | Replacing the Himax firmware (restore image is in `OSHW-SenseCAP-Watcher/Firmware/Himax/`) | Lower; slower and uses ESP32 PSRAM |

Path A was chosen (2026-11-16): the HX6538 runs both networks and only the 128-d vector crosses SPI. The firmware is in `himax/face-fw/`.

## Next step without hardware: cycle-level emulation (optional)

Arm's Corstone-300 FVP models the same Cortex-M55 + Ethos-U55 pair and runs the Vela-compiled `.tflite` files cycle-approximately. On macOS it needs Docker (via Arm's FVPs-on-Mac). Docker isn't installed here, so that's been left for you to decide.
