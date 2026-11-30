# Watcher Lab

Custom firmware for the [SenseCAP Watcher](https://www.seeedstudio.com/watcher), the round-screened AI camera from Seeed Studio. It replaces the stock ESP32-S3 firmware with a knob-and-touch app that tests and benchmarks the hardware, recognises faces, listens for wake words and has a box of toys. There are 12 themes, and you can try the interface in a browser without a Watcher.

![Watcher Lab on three drawn Watchers, in the Buddy, Midnight and Elements themes](docs/images/hero.png)

*All pictures on this page come from the browser emulator, which runs the same interface code as the Watcher. They aren't photos. The test results in them come from the simulator and are invented.*

## Themes

A theme sets the colours, and some also replace the home screen. Midnight is the default. On the Watcher, open **About** and press **Theme** to change it. Your choice is kept after a restart.

![The home screen in all 12 themes](docs/images/themes.png)

| Theme | Look |
|---|---|
| **Midnight** | Deep navy with blue and mint, and one colour per group |
| **Paper** | Light: warm paper, ink text, terracotta and blue |
| **Phosphor** | Green-screen terminal with square corners |
| **Synthwave** | Violet, with magenta and cyan neon |
| **Frost** | Soft slate and pastels, with extra-round shapes |
| **Ember** | Charcoal brown, amber and gold, low in blue for the bedside |
| **Studio** | Black and white with one orange accent |
| **Scroll** | A large list that follows the round edge |
| **Bubbles** | A honeycomb of round buttons |
| **Buddy** | Two eyes that look around; turn the knob for the menu |
| **Flap** | A split-flap departure board |
| **Elements** | A periodic table, with a tile for each group |

Scroll, Bubbles, Buddy, Flap and Elements each have their own home screen and group pages. The other seven share the ring-shaped home screen.

![Group pages in six themes: Midnight, Synthwave, Bubbles, Buddy, Flap and Elements](docs/images/groups.png)

The palettes are in [`ui/ui_themes.h`](ui/ui_themes.h) and the home screens in [`ui/faces/`](ui/faces). The comment at the top of [`ui/ui_home.c`](ui/ui_home.c) explains how to add one.

## What it does

- **Tests and benchmarks:** the catalog has 52 entries, toys included. They cover the CPU, memory, flash, display, touch, knob, LED, audio, SD card, Wi-Fi, Bluetooth, battery, camera and the HX6538 AI chip. Opening a group runs its automatic tests.
- **Face recognition:** enrol people on the Watcher. The HX6538 detects faces and turns each one into a list of numbers (an embedding), and the ESP32-S3 matches it with the people enrolled. This needs separate HX6538 firmware and models, which [aren't included](#whats-not-included).
- **Wake words:** runs Espressif's WakeNet and [microWakeWord](https://github.com/OHF-Voice/micro-wake-word), with tools to record and train your own wake word.
- **Home sensing:** on USB power, the home screen can greet people it knows by name, say "Hi, Stranger" to others, and listen for a custom wake word. Each part needs its own model.
- **Toybox:** 11 entries, including a theremin, camera effects, Body Pong, Rock Paper Scissors, animated eyes, particles and DOOM (you supply the game data).
- **Battery bench:** charges the Watcher, then logs its voltage on battery as it drains. The logging has been tested, but a full drain hasn't been run yet.
- **On your computer:** a browser emulator, a dashboard and a command-line runner. Every result is labelled `hw`, `qemu` or `sim`, so simulated numbers don't pass for measurements. The interface's own emulator readings are labelled `emu`.

## Measured on a Watcher

These come from one Watcher in November 2026. [`docs/LAB_NOTES.md`](docs/LAB_NOTES.md) explains how each was measured and what hasn't been checked.

| What | Result |
|---|---|
| Full-screen fill, display clock at 80 MHz (40 MHz in Seeed's code) | 90.7 fps, up from 50.5 |
| Interface updates, changing area up to 80 × 80 px | 66 fps |
| Interface updates, changing area of 200 × 200 px | 60–61 fps |
| Wait before software audio plays | 15 ms, down from 75 ms |
| Face results while home sensing | 14.2–14.5 a second |
| "Hey Rock" model, average time per run | 2.5–2.6 ms |

## Try it in a browser

You don't need a Watcher or ESP-IDF. You need Python 3.11. From the repository folder:

```bash
python3.11 -m venv tools/.venv
```

```bash
tools/.venv/bin/pip install -r tools/requirements.txt
```

```bash
tools/.venv/bin/python tools/bridge.py --to sim
```

- **Emulator:** http://localhost:8800/emulator/. Use the arrow keys and Enter, or the mouse. Pick a theme from the menu, or add `?theme=buddy` to the address.
- **Dashboard:** http://localhost:8800. Press **Connect**.

## Build the firmware

So far it has only been built on a Mac. The published copy leaves out some files (see [below](#whats-not-included)), and the firmware **hasn't been built from a fresh clone** yet. You need:

- ESP-IDF 5.5.6 in `~/esp/esp-idf-v5.5`. To use another place, edit [`tools/idf-env.sh`](tools/idf-env.sh).
- Homebrew's Python 3.11.
- Seeed's SDK in a folder next to this one, at the commit below, with this project's patch applied.

```
some-folder/
  SenseCAP-Watcher-Firmware/
  watcher-lab/
```

From `some-folder`:

```bash
git clone https://github.com/Seeed-Studio/SenseCAP-Watcher-Firmware.git
```

```bash
git -C SenseCAP-Watcher-Firmware checkout 8e37f7ccd3d836bb99f483e0f6e74e8252406644
```

```bash
git -C SenseCAP-Watcher-Firmware apply ../watcher-lab/firmware/patches/sensecap-watcher-bsp.patch
```

Then, from `watcher-lab`:

```bash
tools/lab.sh build hw
```

Build files go in `~/esp/watcher-lab-build`. `tools/lab.sh qemu` builds the firmware and runs it in Espressif's QEMU. `tools/lab.sh emulator` rebuilds the emulator, which needs Emscripten and a hardware build.

## Flashing

> [!WARNING]
> This replaces the Watcher's stock ESP32-S3 firmware, at your own risk. The `nvsfactory` partition (at `0x9000`) holds your Watcher's **unique identity and keys**. Nobody can give you another copy, so keep its backup safe and private.

```bash
tools/lab.sh flash /dev/cu.wchusbserialXXXX
```

- **Port:** the Watcher shows up as two serial ports, one for the ESP32-S3 and one for the HX6538. Use the ESP32-S3's. On the Watcher used here, its name ended in 3 and the HX6538's ended in 1.
- **Backup:** the first flash saves `nvsfactory` in `backups/`, reading it twice to make sure the copies match. Later flashes check the Watcher's copy against that backup. It does **not** back up the stock firmware. `--full-backup` also saves the first 16 MB, but not all 32 MB.
- **Never use the ESP32-S3's ROM loader (esptool's `--no-stub`) at or above 16 MB (`0x1000000`).** Addresses wrap around to 0. During development, an erase that did this wiped `nvsfactory`, which had to be restored from its backup.
- **macOS driver:** with the built-in USB driver, writes over about 256 bytes arrived corrupted. WCH's CH34x driver fixed that and is faster. The script picks a safe method based on the port name: `wchusbserial` is WCH's driver and `usbmodem` is the built-in one.
- **DOOM:** `--doom` also writes your own copy of the shareware `DOOM1.WAD`. This needs WCH's driver.

To use a Watcher from your computer:

```bash
tools/.venv/bin/python tools/bridge.py --to /dev/cu.wchusbserialXXXX
```

```bash
tools/.venv/bin/python tools/labctl.py --to /dev/cu.wchusbserialXXXX suite --out reports/
```

Run one at a time, since they share the port. Reports can include nearby Wi-Fi names and device addresses, so check them before sharing. Git ignores `reports/`.

## What's not included

- **The "Hey Rock" model and voice recordings.** They come from one person's voice. The code is set up to skip "Hey Rock" when the model is missing, and the "Hey Jarvis" test model is included. To train your own, see [`training/README.md`](training/README.md). Its training data makes the result non-commercial.
- **Face models and HX6538 firmware.** The model weights are for non-commercial research only. Sources and steps are in [`himax/face-fw/README.md`](himax/face-fw/README.md). Face data is biometric data, so ask people before enrolling them and check your local law.
- **DOOM game data**, device backups and test reports.

## Project layout

| Folder | Contents |
|---|---|
| [`ui/`](ui) | The Watcher's interface (LVGL 8.4), shared by the firmware and the emulator |
| [`firmware/`](firmware) | ESP-IDF project, tests, home sensing and toys |
| [`emulator/`](emulator) | The interface compiled to WebAssembly, in a drawing of the Watcher |
| [`console/`](console) | Browser dashboard |
| [`protocol/`](protocol) | [Serial protocol](protocol/PROTOCOL.md) and the [test catalog](protocol/catalog.json) |
| [`tools/`](tools) | Build, flash, bridge, simulator and command-line tools |
| [`training/`](training) | Wake-word recording and training |
| [`himax/`](himax) | Face-firmware notes and speed estimates for the HX6538 |
| [`docs/`](docs) | [Lab notes](docs/LAB_NOTES.md) and the images on this page |

## Licences

Watcher Lab's own code is under the [GNU General Public License, version 3](LICENSE) (GPL-3.0). Third-party parts, such as the DOOM engine, keep their own licences. [`THIRD_PARTY.md`](THIRD_PARTY.md) lists them, and explains what to sort out **before sharing compiled firmware**: some parts may not be compatible with the GPL.

This is an independent project, not made or endorsed by Seeed Studio.
