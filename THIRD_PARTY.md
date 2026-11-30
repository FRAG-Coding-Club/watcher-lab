# Third-party code and assets

Watcher Lab's own code is under the GNU General Public License, version 3 ([`LICENSE`](LICENSE)). That includes `dg_watcher.c` and `dg_watcher.h`, which connect the DOOM engine to the Watcher. The parts below come from other projects and keep their own licences.

## In this repository

| What | Where | Source | Licence |
|---|---|---|---|
| DOOM engine (doomgeneric), with a few edits marked `WATCHER:` plus `dg_watcher.c` | `firmware/components/doomgeneric/`, used by `firmware/main/toy_doom.c` | [ozkl/doomgeneric](https://github.com/ozkl/doomgeneric) at `e257a09` | Its `LICENSE` is GPL-2.0. Most source files also allow any later version. Six upstream files have no licence notice of their own: `doomgeneric.c`, `doomgeneric.h`, `dummy.c`, `doom.h`, `config.h` and `mus2mid.h` |
| `sscma_client`, modified | `firmware/components/sscma_client/` (changes are listed in its `WATCHER_LAB.md`) | [Seeed-Studio/SenseCAP-Watcher-Firmware](https://github.com/Seeed-Studio/SenseCAP-Watcher-Firmware) at `8e37f7c`, plus [pull request 70](https://github.com/Seeed-Studio/SenseCAP-Watcher-Firmware/pull/70) | Apache-2.0, see its `license.txt` |
| Patch to Seeed's board support package | `firmware/patches/sensecap-watcher-bsp.patch` | Same Seeed repository | Apache-2.0 |
| `esp_codec_dev` 1.5.11, modified (the change to its `CMakeLists.txt` is marked `WATCHER-LAB PATCH`; its `README.md` also differs from the published checksum) | `firmware/components/esp_codec_dev/` | Espressif | Apache-2.0, see its `LICENSE` |
| ZL38063 driver and library, part of `esp_codec_dev` | `firmware/components/esp_codec_dev/device/zl38063/` | Microsemi | MIT, see its `LICENSE.txt` |
| "Hey Jarvis" wake-word model | `firmware/models/hey_jarvis.*` | [esphome/micro-wake-word-models](https://github.com/esphome/micro-wake-word-models), by Kevin Ahrendt | Apache-2.0 |
| Wake-word runtime, a port of ESPHome's `micro_wake_word` | `firmware/main/mww.cc` | [ESPHome](https://github.com/esphome/esphome), copyright 2019 ESPHome | GPL-3.0 (ESPHome's licence for its C++ code), see [`LICENSE`](LICENSE) |
| Element symbols, drawn with Montserrat Bold | `ui/element_glyphs.c` | [Montserrat](https://github.com/JulietaUla/Montserrat) | Font: SIL OFL 1.1 |
| LVGL 8.4 and cJSON, compiled into the emulator | `emulator/web/watcher_emu.wasm` | [LVGL](https://github.com/lvgl/lvgl), [cJSON](https://github.com/DaveGamble/cJSON) | MIT |
| Montserrat and Font Awesome symbols in LVGL's built-in fonts | `emulator/web/watcher_emu.wasm` | LVGL | Fonts: SIL OFL 1.1 |

**Before you share compiled firmware:** it combines GPL code (this project, the ESPHome port and the DOOM engine) with parts under other terms. Espressif's esp-sr may only be used on Espressif products, which may conflict with the GPL. The six DOOM files above also don't say whether GPL-3.0 is allowed. Sort out both before sharing a firmware image. This repository has source code and the browser emulator, but no compiled Watcher firmware. The emulator doesn't include DOOM, esp-sr or the wake-word code.

## Not in this repository

| What | Why | Where to get it |
|---|---|---|
| Seeed's SDK | Used from its own clone | [SenseCAP-Watcher-Firmware](https://github.com/Seeed-Studio/SenseCAP-Watcher-Firmware) |
| Face-recognition models and the HX6538 firmware image | The model weights come from InsightFace and are for **non-commercial research only** | `himax/face-fw/README.md` |
| Models used for the Vela estimates | They belong to Himax and Seeed | `himax/RESULTS.md` |
| "Hey Rock" wake-word model | Trained on one person's voice, with CC-BY-NC-4.0 negative data | Train your own: `training/README.md` |
| DOOM game data (`DOOM1.WAD`) | Belongs to id Software | Use your own copy |
| Espressif components, including esp-sr | The ESP-IDF component manager downloads them, and each has its own licence. esp-sr may only be used on Espressif chips | `firmware/main/idf_component.yml` |

SenseCAP and Seeed Studio are names of Seeed Technology. This is an independent project, not made or endorsed by Seeed.
