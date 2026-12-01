# Watcher Lab: lab notes

Detailed working notes: design, measurements and what was learned, with the date of each entry. Start with the [README](../README.md). Entries describe one Watcher on the date shown, and older ones may be out of date. Paths are relative to the repository root. Test reports, voice recordings, device backups, the "Hey Rock" model and the face models aren't published (see [THIRD_PARTY.md](../THIRD_PARTY.md)).

Watcher Lab is a diagnostic and benchmark lab for the SenseCAP Watcher that doesn't depend on Seeed's SenseCraft software. It has four parts:

- **Firmware:** custom ESP-IDF firmware for the ESP32-S3, with 35 tests.
- **On-device app:** knob/button/touch UI on the round screen, plus a browser emulator that runs the same UI code.
- **Console:** a browser dashboard that runs tests and shows live output.
- **CLI:** a command-line runner that writes JSON and Markdown reports.
- **Himax estimates:** offline Vela estimates for models on the HX6538.

Hosts talk to the device over **WLP**, a newline-delimited JSON protocol (`protocol/PROTOCOL.md`). The same protocol works with the real device over USB serial, with the firmware running in QEMU, and with a Python simulator. Every result carries its source (`hw`, `qemu` or `sim`), and anything that isn't from hardware is labelled "not a measurement" everywhere it's shown.

## First hardware run (2026-11-19)

The stock ESP32 firmware has been replaced by the lab. `nvsfactory` was backed up first and is verified intact after every flash. The Himax still runs Seeed's stock firmware.

**Flashing on this Mac needs workarounds.** `tools/lab.sh flash` handles them all:
- The USB bridge corrupts writes over about 256 bytes, so flashing uses 256-byte blocks.
- The ROM loader wraps at 16 MB.
- The ports re-enumerate after every reset.

Measured on hardware, with the platform reported as `hw`:

| Test | Result |
|---|---|
| sys.info | ESP32-S3 rev 0.2, 8 MB PSRAM, 32 MB flash |
| io.i2c_scan | all 5 expected parts: ES7243E mic ADC, ES8311 codec, PCA9535 expander, PCF8563 RTC, SPD2010 touch |
| power.battery | 4182 mV, 100%. The BAT_DET pin reads "absent" anyway, so the test now trusts the voltage |
| himax.info / invoke | stock firmware 2024.08.16, pet detection; 78 ms inference, 9–11 inferences/s (before the face firmware, 2026-11-20) |
| lcd.fill | 50.5 fps full screen, 16.3 MB/s (QSPI @ 40 MHz) |
| cpu.int / cpu.float | 5.3k / 44 MFLOPS per core; dual-core scaling 1.4× |
| mem.bw | PSRAM memcpy 21 MB/s. The SRAM figure (356 MB/s) uses 4 KB blocks that sit in cache, so it overstates |
| flash.read | 5.0 MB/s with 4 KB chunks, 6.8 MB/s with 64 KB |
| nvs.rw | 1.3k writes/s, 7.8k reads/s |
| crypto.hw | SHA-256 79 MB/s, AES-128-CBC 48 MB/s |
| wifi.scan | 18–22 APs, best −44 dBm, on a fresh boot. **Fails later in a run**, see below |
| ble.scan | 105 advertisers in 5 s, best −29 dBm |

**Fixed during the run:**
- LCD SPI chunking is now `BSP_LCD_SPI_DMA_SIZE_DIV=16`, as in Seeed's factory firmware. Before, every flush failed with "Failed to allocate priv TX buffer".
- `lcd.fill`, `mem.bw` and `flash.read` now size their buffers from what's actually free.
- Wi-Fi is stopped after each scan.

**Internal RAM was the open problem; fixed the same day** (see "RAM and performance tuning" below):
- Before: about 68 KB of internal RAM free after boot, largest block 31 KB.
  - Wi-Fi (about 70 KB while up) failed after the Himax, display and benchmark tests had run.
  - BLE was never shut down: after `ble.scan` even the test runner couldn't start a task.
- The walkie-talkie needs Wi-Fi, audio, display and Himax at the same time, so this had to go first.

## RAM and performance tuning (2026-11-19, on hardware)

All 25 automatic tests pass after these changes, including Wi-Fi and BLE scans repeated in one run.

**Internal RAM**

| | Before | After |
|---|---|---|
| Static internal RAM (DIRAM) used by the image | 247 KB | 158 KB |
| Main heap region at boot | 148 KB | 235 KB |
| Free internal RAM, idle | 68 KB (largest block 31 KB) | 130 KB (largest 64 KB) with the display's draw buffers in internal RAM; 154–182 KB (largest 76–104 KB) without |

What moved it (`firmware/sdkconfig.defaults`, `firmware/CMakeLists.txt`):
- Big static buffers go to PSRAM (`EXT_RAM_BSS_ATTR` + `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY`): the UI's state and the 8 KB serial line buffer (about 51 KB together).
- LVGL allocates from PSRAM first (`LV_MEM_CUSTOM_ALLOC` → `heap_caps_malloc_prefer`). Plain `malloc()` would put LVGL's small objects in internal RAM.
- Wi-Fi: 6 static RX and 6 static TX buffers instead of 10–16, block-ack window 6. Its and lwIP's "copy hot code to IRAM" options are off.
- NimBLE allocates from PSRAM.
- Wi-Fi and BLE are torn down after each scan (`tests_radio.c`).

**Speed**

| Test | Before | After |
|---|---|---|
| cpu.int, per core | 5.3k | 9.2k |
| cpu.float, per core | 44 MFLOPS | 87 MFLOPS |
| Dual-core scaling | 1.4× | 1.8× |
| flash.read (4 KB / 64 KB chunks) | 5.0 / 6.8 MB/s | 6.0 / 8.5 MB/s |
| lcd.fill, full screen | 50.5 fps (QSPI 40 MHz) | 90.7 fps, 29.4 MB/s (QSPI 80 MHz) |

- The firmware was compiled with `-Og` (ESP-IDF's debug default). It now uses `-O2` (`CONFIG_COMPILER_OPTIMIZATION_PERF`). The Himax handshake still works (GitHub issue #69 reported it failing with `-Os` in Seeed's factory firmware).
- Flash runs in QIO (4 data lines) instead of DIO, as in Seeed's factory firmware. The QEMU build stays on DIO.
- The display's QSPI clock is 80 MHz instead of Seeed's 40 MHz. It looked clean on this unit (checked by eye: no speckles, colour errors or shifted lines). To go back to 40 MHz, touch `firmware/CMakeLists.txt` (CMake reads the setting only when it configures), then run `LAB_LCD_MHZ=40 tools/lab.sh build hw`.

**Second pass (later on 2026-11-19): more internal RAM, same speed**

| | Before | After |
|---|---|---|
| Static internal RAM (DIRAM) | 155.6 KB | 137.1 KB |
| Free internal RAM at boot | 126 KB (largest block 62 KB) | 144.5 KB (largest 80 KB) |
| Free internal RAM after the whole benchmark set (Himax, Wi-Fi, BLE all used) | 95 KB (largest 31 KB) | 129 KB (largest 56 KB)* |

\* measured with FreeRTOS in flash, which was then reverted (it accounts for ~10 KB of the gain).

- BLE controller code runs from flash (`CONFIG_BT_CTRL_RUN_IN_FLASH_ONLY`, ~20 KB): BLE is only used for scans and is shut down after them.
- SPI-slave ISR out of IRAM (nothing here is an SPI slave); ring buffers in flash.
- Console task stack 6 → 4 KB: it peaked at 2.1 KB, including clip uploads.
- **Kept in IRAM:** FreeRTOS. From flash it saved ~10 KB, but Hey Rock inference looked ~4% slower (median 2.61 vs 2.51 ms). The flash-side runs overlapped with the device's UI being used, so this isn't a clean measurement, but the safe call was to keep it.
- Benchmarks before/after (cpu, dsp, rtos latency, memory bandwidth, flash, crypto, LCD, audio, wake words, Himax) agree within run-to-run noise.
- **`sys.memory` no longer reports "lowest ever".** ESP-IDF's `heap_caps_get_minimum_free_size()` adds up each heap's own low point, reached at different times. It read 9.6 KB while ~88 KB was really free: the Hey Rock arena (30 KB) briefly filled one small 32 KB heap. Internal RAM is several heaps: the main region, the 256 KB internal/DMA reserve (`SPIRAM_MALLOC_RESERVE_INTERNAL`, carved out at boot), and small leftovers.
- **`sys.tasks`** (new) lists every task's stack size, high-water mark and location, plus the most stack any test has used (3.1 KB of the worker's 16 KB over the full suite).

**Audio latency: 75 → 15 ms.** The I2S DMA ring was ESP-IDF's default 6 × 240 frames (90 ms each way), so audio written by software waited ~75 ms before playing. It's now 4 × 120 frames (30 ms; `BSP_I2S_DMA_DESC_NUM/FRAME_NUM` in `firmware/CMakeLists.txt`, a small patch to Seeed's BSP). Every audio test now reports I2S queue overflows: `dropped_audio_blocks` for the mic, `tx_underrun_blocks` for the speaker. All were 0 with a host streaming over serial (mic.level, mic.spectrum, wake.word, wake.custom, audio.tone, audio.loopback). WakeNet's frame compute peaks at 4.9 ms of its 32 ms frame, far inside the 30 ms ring.

**SD card fix.** The SD card shares SPI2 with the Himax. Until the Himax driver starts, its chip select (GPIO21) floated, the Himax answered too, and SD transfers crawled through CRC retries (1 MB read in ~3 min). The firmware now holds GPIO21 high from boot: 4 MB now writes at 1.1 MB/s and reads at 0.7 MB/s (62.5 GB SDHC card, 20 MHz SPI).

**Can the screen do 60 fps? Yes, when only part of it changes.** `lcd.partial` animates a square of a given size on top of the screen and counts real flushes:

| Area changing each frame | Before | After |
|---|---|---|
| Up to 80 × 80 px | ~33 fps | 66 fps |
| 200 × 200 px | ~33 fps | 60–61 fps |
| 300 × 300 px | – | 30 fps |

- The old cap came from LVGL's 30 ms refresh period. It's now 15 ms (`CONFIG_LV_DISP_DEF_REFR_PERIOD`), so 66 fps is the ceiling. The panel itself refreshes at about 60 Hz, so going higher wouldn't show.
- LVGL now draws into two 412 × 40-line buffers in internal DMA RAM (about 66 KB in total) instead of PSRAM. That took the 200 px square from 51 to 60 fps.
- With partial updates, drawing time limits the rate, not the bus: 80 MHz QSPI didn't change these numbers.
- The showcase app still averages about 17 fps, because it redraws a full-screen colour wheel every frame.

**Interactive tests (2026-11-19, with you at the device):**

| Test | Result |
|---|---|
| led.rgb | hue sweep and R/G/B/W seen ✓ |
| audio.tone | 440 Hz, 100 Hz–8 kHz sweep and melody heard ✓. The sweep crackled: it computed double `pow`/`sin` per sample (no double FPU), up to 17.2 ms per 20 ms chunk, so the I2S buffer ran dry. Now float with a per-sample frequency step: 0.35 ms per chunk |
| mic.level | noise floor −68 dBFS; speech −47 to −55 dBFS RMS; a clap peaked at −32 dBFS. Speech is quiet relative to full scale: check the ES7243E gain before relying on the wake word ✓ |
| knob.input | rotation both ways ✓. Every press lit the new press indicator ✓. The test now counts raw button down/up and ends on a 4 s hold |
| touch.trace | lines drawn on screen, 94 reports, x 55–387 / y 56–286 ✓ |
| audio.loopback | Old method: 62.9–102.8 ms, varying run to run in 5–20 ms steps. Within a run the 100 ms chirp and a 20 ms click always agreed (±0.4 ms), so the spread wasn't about the sound: the test timed audio by counting samples from its own write/read calls, and those include whatever the driver's buffers held. Now timed from I2S DMA-block interrupts: **2.2 ms** chirp / 2.4 ms click round trip (DMA out → codec → speaker → air → mic → codec → DMA in), repeatable to 0.06 ms over 5 runs; audio written by software waits **75 ms** in the driver's TX buffer before it plays (`output_queue`) ✓ |
| himax.camera | 240×240 JPEG at ~2.4 KB. 10.1 fps on the chip, 3.3 fps delivered over serial. "person" (class 2) detected in 41/41 frames, best score 90. **Boxes are centre-based** (verified) ✓ |
| sd.rw | skipped: no card inserted |

Earlier, the old knob app missed short clicks. That came from how iot_button classified clicks, not from the hardware: the raw down/up signal was reliable.

## Status (2026-11-16, before hardware arrives)

| Area | Tests | State |
|---|---|---|
| SoC: chip info, heap, CPU int/float, esp-dsp SIMD, RTOS latency, memory bandwidth, flash, NVS, crypto | 10 | **Pass in QEMU** (functional only; QEMU timings aren't real) |
| Wake word: model census (`wake.models`) | 1 | **Pass in QEMU** for the 4 WakeNet9 models; memory figures are real (see below) |
| Wake word: live mic (`wake.word`), clip/corpus scoring (`wake.eval`) | 2 | Compiles; hardware only (QEMU can't execute esp-sr, see below) |
| I2C scan, battery/charger, RGB LED, knob, LCD fill rate, LVGL showcase, touch trace | 7 | Compiles; not yet run on hardware |
| Speaker tones, mic level, live spectrum, speaker→mic latency | 4 | Compiles; not yet run on hardware |
| microSD throughput, Wi-Fi scan, BLE scan | 3 | Compiles; not yet run on hardware |
| Himax: chip identity, inference rate, live camera + detections | 3 | Compiles; not yet run on hardware |
| Custom wake word "Hey Rock" (`wake.custom`, `wake.custom_eval`), microWakeWord on TFLite Micro | 2 | **Runtime works in QEMU** (validated with the official "Hey Jarvis" model); "Hey Rock" itself not trained yet, see `training/README.md` |
| Face ID (`face.enroll`, `face.id`, `face.db`) | 3 | Face firmware flashed 2026-11-20 (`tools/himax_flash.py`); face mode runs at ~15 fps with 128-d embeddings. First enrolment 2026-11-20: `face.id` recognised every face it saw (161 in 20 s, ~12 fps, mean cosine 0.48). See `himax/face-fw/README.md` |
| HX6538 model estimates (person, face detect, face embedding) | 3 models | **Done offline with Vela**, see `himax/RESULTS.md` |
| Dashboard and simulator | | **Working** against both the simulator and QEMU |

## On-device app and emulator

The firmware's main interface is an **on-device app** on the round screen (`ui/`, LVGL 8.4). A host is optional.

- **Home:** a ring of test categories. Turn the knob to move, press to open.
- **Group page** (since 2026-11-19): opening a group runs its automatic tests (checks and benchmarks) one after another.
  - Each test is a card that fills in with its metrics as its result arrives, so the page ends up as the group's results.
  - The rim shows overall progress, then green (all passed) or amber.
  - Turn the knob to move between cards. Press a live card to open it; press an automatic one to run it again.
  - Cards scroll between the `‹` button and the rim ring, never over either.
  - Live tests (streams, demos, apps and tests with a choice) are cards you open. Tests that need a clip from the host (`wake.eval`, `wake.custom_eval`) are listed but not run.
  - If another test holds the device ("busy", e.g. one a host left running), the UI stops it and retries once.
- **Live test screen:** starts at once, with no intro screen.
  - A progress/status ring around the rim. Blue while running, then green, red or amber for the result.
  - Live views: camera with detection boxes, mic level meter, spectrum bars, a wake-word lamp.
  - Afterwards: scrollable metrics, then the test's description.
  - Choices (wake word, `face.db` list/merge/forget) show above the button. Turn the knob to switch: a running test restarts with the new choice; after a result, the next press runs with it.
- **Results:** the session's history.
- **About:** device info, plus Restart and Power off. Both ask for a second press to confirm.
- **Interactive tests** run as full-screen apps: the knob test, touch paint, and the LVGL showcase (colour wheel driving the RGB LED).
- **Input:**
  - Turn = next/previous, click = open/run/stop, hold ~0.8 s = back.
  - Touch: tap items, tap the centre, swipe right or tap `‹` for back. After a screen change, a finger that is still down is ignored until it lifts.
  - Every screen but home has a `‹` button. With the knob, turning up past the top of a page (or past the first choice) selects it, and a press goes back. Both touch-only and knob-only navigation reach everything.
  - Every action works with the knob alone and with touch alone.
- **Host runs are mirrored.** When a host starts a test, the screen shows it live.

**Browser emulator** (`emulator/`):

```bash
tools/lab.sh emulator
```

Then open http://localhost:8800/emulator/. Add `--to qemu` to drive the real firmware in QEMU instead of the simulator.

- **Same code:** the same `ui/ui.c`, compiled to WebAssembly with Emscripten. Its LVGL configuration is generated from the hardware build's `sdkconfig.h`: same fonts, widgets, DPI and 16-bit colour.
- **Device drawing:** the white W1-B body is drawn to scale, with the camera, LED window, mic slot and knurled knob in place.
  - Dimensions: 65 × 69 mm, per [Mouser](https://www.mouser.com/new/seeed-studio/seeed-studio-w1-a-w1-b-sensecap-watchers/) and [Kamami](https://kamami.pl/en/intelligent-camera-modules/1201766-sensecap-watcher-w1-b-agent-ai-esp32-s3-biala-obudowa.html).
  - Shape and component positions: measured from Seeed's front photo, then checked by overlaying the outline on it.
- **Input:**
  - Scroll the knob to turn it, click to press, hold for back.
  - Arrow keys, Enter and Esc work too.
  - Mouse = touch.
- **The RGB LED lights** when the UI drives it.
- **Speed is not emulated.** It runs at your computer's pace. Results the UI measures itself (knob, touch, showcase FPS) are tagged `emu`, never `hw`. A hidden browser tab throttles animation to about 1 FPS.

**Firmware wiring** (`firmware/main/lab_ui_port.c`):
- **Messages:** every WLP message the device emits is copied to a queue the UI drains on the LVGL task, except camera blobs. UI requests go through the same serialised dispatcher as host requests.
- **Input:** the knob and button are read directly (Espressif `knob` + `button` components). The BSP's LVGL encoder is disabled.
- **Touch filter:** the SPD2010 is polled (no interrupt line). A poll between two of its reports comes back empty, which LVGL reads as a lift, so one press became a burst of taps once LVGL polled every 15 ms. The firmware holds the touch for 70 ms through empty polls and logs `touch: N ms press, M empty-poll gaps bridged` on each lift. Confirmed on the device (2026-11-19): most presses had 1–3 gaps bridged, each of which used to be a separate tap.
- **Ghost touches:** with nobody touching it, the SPD2010 sends stray single reports of strength 2 (0–255 scale), mostly near the rim at the corners of its grid, in bursts, each followed by a strength-0 "lift" (logged 2026-11-20). Seeed's LVGL callback ignores strength, so each one was a tap: Camera FX switched effects by itself and the toybox list opened theremin or plasma while scrolling. The firmware now reads the controller itself: a report counts as a touch only when its strength is over 20; weaker ones are ignored as ghosts, and strength 0 is a lift. A press starts on its first strong report. (Until 2026-11-21 a press instead needed 2 reports in a row at about the same spot, 4 if all were ghost-weak. That stopped phantom presses in a 70 s Camera FX run with nobody touching; the strength limit replaced it.) The lift log line adds the peak strength and how many weak reports were ignored. The Touch inspector in the toybox shows each report's strength live.
- **Camera:** `himax.camera` hands decoded frames straight to the UI. It only sends JPEGs over serial when a host started the run.

## Home sensing (2026-11-21)

While the home screen is shown **and USB power is present**, the firmware runs face recognition on the HX6538 (face firmware, matched against the people enrolled with face.enroll) and the "Hey Rock" wake word on the mic, in the background (`firmware/main/lab_sense.c`). The centre circle shows what it saw or heard:

- **Someone in view:** a halo around the circle, mint for anyone, green for an enrolled person, with "Hi, <name>" once per arrival. It fades 2.5 s after the last face.
- **Someone not enrolled:** "Hi, Stranger" (mint), once per arrival. Only every 3rd face frame carries an embedding, so a stranger needs 5 checked frames in a row with no match (about 1 s) and no match in the last 3 s; a recognised name is likewise held for 3 s, so one near-miss on an enrolled face doesn't flip the greeting. `home.sense` counts `strangers_greeted`. Not yet seen with a real stranger in front of it.
- **"Hey Rock":** two amber ripples, the word in a chip, and an amber LED blink.
- **Running:** small eye and note icons at the top of the circle (there is no microphone symbol in the font).

It starts 3 s after home appears and only when no test has run for 8 s, so browsing past home or a host suite doesn't start it. It stops when you leave home or unplug USB. Every test start pauses it completely first (in the registry worker: Himax out of face mode, mic and model released), so no test's numbers include it, and nothing is sent to the host. If the face firmware or the Hey Rock model is missing, that part is skipped until the next boot.

`home.sense` (System) reports what it did since boot. Measured on the Watcher (2026-11-21): face results at 14.2–14.5 fps, Hey Rock Invoke 2.5–2.6 ms on average (9 ms at most), no dropped mic blocks, internal RAM never below 59 KB free. Afterwards himax.camera (14.5 fps from the chip), wake.custom and himax.info ran normally. **Not checked yet:** that a face in front of it is detected and greeted (no face was in view in these runs), a real "Hey Rock", and knob/touch feel on home while it runs. The effects were checked in the emulator, which can fake the events: `__emu.ccall('emu_sense', null, ['number','number','string'], [1, 1, 'Alex'])` (kind 0 state, 1 face, 2 wake).

**Dropped mic audio and low internal RAM (2026-12-01, fixed and tested on the second Watcher).** A reading there of 31 dropped blocks and 10 KB of free internal RAM turned out to be two separate problems. Each run below started with a restart, then 66 s of sensing with nothing sent from the host. `dropped_mic_blocks` counts I2S DMA overflows. Each DMA buffer holds 7.5 ms of audio, not the 20 ms the code reads at a time. "Lowest free RAM" is sampled every 500 ms and at a few other points, so short dips can be missed.

| Run | Dropped blocks | Invoke max | Lowest free internal RAM |
|---|---|---|---|
| Before, nobody in view (1 run) | 0 | 3.8 ms | 60 KB |
| Before, face in view (4 runs) | 16, 31, 66, 67 | 34–35 ms | 46–48 KB |
| Fix 1, face in view (5 runs) | **0 in all 5** | 5.8–5.9 ms | 46–50 KB |
| Both fixes, face in view (3 runs) | **0 in all 3** | 5.9 ms | **108 KB** |

1. **Mic drops with a face in view.** The Hey Rock task had priority 3 and was pinned to core 1. LVGL (4), `sscma_client_process` (5) and `lab_console` (6) aren't pinned, so they could hold it up for longer than the 30 ms mic ring. Its priority is now 7 (`WAKE_PRIO` in `lab_sense.c`). That fixed the drops, but it doesn't show which task caused them. Face results stayed at about 11–13 a second with faces in view.
2. **Internal RAM used up by `list`.** cJSON makes one small allocation per value, and `malloc()` puts anything under 1 KB in internal RAM. A `list` reply copies the whole catalog. With fix 1 only, one `list` during sensing left 7.5 KB free, and 12 left about 30 bytes (7.5 and 0.03 KB; it didn't crash). `catalog-check` and `suite` both send `list`, and the 16.9 and 10 KB readings came after runs of those, so `list` is the likely cause. cJSON now uses PSRAM first (`json_malloc` in `lab_main.c`). With both fixes, the lowest readings were 108.5 KB with one `list` and 104 KB with 12.

Before sensing starts, free internal RAM went from 110 KB (largest block 56 KB) before either fix to 162 KB (120 KB) with both. After the fixes, the automatic suite gave 25 passes and 3 skips. CPU, memory, display, audio and NVS results were about the same. With JSON in PSRAM, `himax.camera` still got 14.5 fps from the chip. The QEMU build compiles. Not tested: a spoken "Hey Rock" with a face in view, or either fix on the first Watcher.

**The suite could enrol a face.** `labctl.py suite` ran `face.enroll`, which saves the face of whoever is in view. It now skips that test unless `--only face.enroll` names it. The dashboard's **Run all** button would have run it too, and now always skips it. On the Watcher, opening the group never ran it. The saved profile was deleted the same day (`face.db action=forget_all`; it was the only one). Before that, it gave a first recognition check on this unit: in a later `home.sense` reading (73 s of sensing), 51 of 710 results with a face matched it. Embeddings only come every third frame or so. No mic blocks were dropped, and the lowest free internal RAM was 95 KB.

## Battery bench (2026-11-21)

`power.bench` (I/O) measures how long the battery lasts under the home-sensing load and which voltage goes with how much runtime is left:

1. **Charge:** on USB until the charger's STDBY pin says done at 4.15 V or more, held for 60 s.
2. **Unplug:** the screen says "Full. Unplug USB to start the drain."
3. **Drain:** face recognition + Hey Rock + screen at the BSP's 100% backlight, no Wi-Fi. The voltage (average of 16 ADC reads) is logged every `interval_s` (10 s) to the lab's NVS as it is taken, until `floor_mv` (3300 mV, three samples in a row; then it powers off) or until the power cuts out. Plugging USB back in ends it too.
4. **Report:** after recharging, open it again: it opens on `report` (opening a live test on the Watcher starts it at once, and a new run erases the old log, so `run` is never the default; turn the knob to `run` and press to start one). A dial press during a run stops it and keeps the log. The report gives a table of voltage at 100, 95 ... 0 % of the runtime left (from a median-of-5 smoothed drain curve), Seeed's formula's percent at the same voltages, drain time, charge time and up to 400 raw samples.

A run the power cut short is closed at its last sample on the next boot ("power lost"). "Percent" in the report is runtime left at this load, not charge; a lighter load runs longer at every voltage. Nothing uses the table yet: Seeed's formula still sets the percentage everywhere. `start=now` skips the full check (recorded as "not verified"); `start=now_on_usb` drains without unplugging, for testing the logging only.

Checked on the Watcher: logging, stop, report, and a hard reset mid-run (reported as "power lost" with every sample kept); the charge phase reaching "Full. Unplug USB". **Not yet run for real:** the drain needs you to unplug it and takes hours.

**Charger pins:** Seeed's `bsp_system_is_charging()` returns true when the CHRG pin is high, but chargers of this kind pull CHRG low while charging. At 4.19 V on USB this unit reads CHRG high and STDBY low: "charging and full" in Seeed's reading, "not charging, full" if CHRG is active-low (more likely). Not confirmed, so the bench's "full" ignores CHRG and its log keeps both raw pin levels; a real charge from low will settle it. power.battery's `charging` field still uses Seeed's reading.

## Toybox (2026-11-19)

A home-screen group of demos that show off and stress the hardware. All are "live" cards (they never auto-run).

| Demo | What it does | Measured on hardware |
|---|---|---|
| Watcher eyes | Cartoon eyes follow the person the HX6538 detects (boxes only, no images), blink, wander when nobody is there; tap to poke | NPU 9.5 results/s. Left/right direction not yet checked by eye |
| Theremin | Touch to play: angle = pitch (220–880 Hz), distance from centre = volume; knob = waveform. 5 ms synth blocks on the 15 ms audio path | 0 underruns; sound not yet judged |
| Particle storm | Balls bouncing in the round screen; knob ±10, touch pulls. Reports the most balls at 55+ fps | not yet run on hardware |
| Touch inspector | A crosshair per finger the SPD2010 reports, with a ring that grows with its strength (0–255) and its x, y. Coloured when strong enough for the ghost filter to count it (over 20), grey when weaker. Shows the filter's state, weak reports ignored, and the most fingers at once (the driver passes up to 5; the filter and LVGL use only the first) | Opens and reports on the Watcher (a 5 s run: 107 reports, peak strength 115). Multi-touch works: two and three fingers each got their own crosshair (checked by eye, 2026-11-21); four and five not tried. No Done button (it sat under the fingers): a dial press exits, as the screen says |
| Plasma: 1 vs 2 cores | Per-pixel plasma straight to the panel, 5 s per mode | 33.5 fps one core, 54.3 fps two cores (1.62×) |
| Burn-in | Both cores, Wi-Fi scans, NPU, speaker + mic, LED; live temperature dashboard | 20 s: 37.9 → 46.9 °C, 51 + 58 M float ops/s, 8 scans, NPU 10.9/s, internal RAM ≥ 70 KB. 6 audio blocks dropped while Wi-Fi started (see below) |
| DOOM | doomgeneric (GPL-2.0) + shareware DOOM1.WAD v1.9, straight into E1M1. Quitting pauses; opening again resumes. View zoomed 1.15× (top corners clip), fps readout at the top | 50–52.6 fps at 1.15×; 4 launch/quit cycles in a row; 3.3 MB PSRAM held while paused |
| Rock Paper Scissors | Gesture model (HX6538 model 3): beeped countdown, the Watcher picks at random, your hand is the best box around "shoot"; first to 3 | needs a person to judge |
| Body Pong | Person model (4): your left/right position steers the paddle (mirrored like a selfie); knob or drag overrides for 2 s | needs a person to judge |
| Camera FX mirror | Raw frames (AT+SAMPLE, no model) at 416×416 with 7 effects on the ESP32: mirror, thermal, edges, pixels, pop art, trails, motion only | 15.0–21.4 fps by effect since the camera's frame length was shortened (mirror, thermal, pixels ~21; edges 15); 480 px 16.4–17.3. Before: 14.6 for all (the camera's stock rate), and 9.2–12.9 before that. See "Camera FX speed" below |
| Visitor log | Person model (4): arrivals and departures (1 s debounce), last 12 visits with snapshots. (Cats and dogs went with the pet model, which the face firmware overwrote.) | 9.8 results/s on the pet model; 14.1/s on model 4, logged a person arrival |

- **Code:** firmware in `firmware/main/tests_toy.c`, `tests_himax_toys.c` and `toy_doom.c` (+ `firmware/components/doomgeneric/`), screens in `ui/ui.c`, simulator versions in `tools/labsim.py`. The Toybox icon is an original outline toy chest, generated by `ui/tools/make_toybox_icon.py` into `ui/toybox_icon.c`.
- **Drawing straight to the panel** (Plasma, DOOM) goes through `firmware/main/lab_panel.c`. It shares the LCD's transfer-done callback with LVGL, and holds the LVGL lock only while its own transfers are in flight, so the knob keeps working.
- **DOOM controls:** knob detent = turn 15° (×1.5 when spun fast), knob held = fire, on-screen stick = move/strafe, USE button = doors and respawn (hold 2 s: restart the level), 5 s knob hold = quit. Quitting pauses the engine (its globals can't be reset): the next launch resumes, any number of times per boot, with DOOM's clock frozen while paused.
- **DOOM's memory:** the WAD is read from flash on demand (no 4 MB copy). Paused, DOOM keeps 3.3 MB of PSRAM (3 MB zone, which fits all of E1M1–E1M9 on the host, plus framebuffer); camera toys, wake words and the suite all run alongside it.
- **The HX6538's stock firmware** (2024.08.16) held four models: 1 Person, 2 Pet (cat/dog/person), 3 Gesture (rock/paper/scissors), 4 Person, all ~10 results/s. Raw frames (AT+SAMPLE) at 240/416/480/640×480 come at ~14 fps. No on-chip actions, thresholds or LED commands. The chosen model survives an ESP32 reset, so every Himax test switches to the one it needs and the toys restore the default. `himax.caps` (Vision) lists all of this.
- **Camera FX speed (2026-11-20).** Per frame: JPEG decode ~46–52 ms (Seeed's `esp_jpeg_simd` build), effect 14–60 ms, LVGL drawing hidden behind the next decode. Run one after the other, decode + effect gave 9.2–12.9 fps. Three changes, each with an A/B switch:
  - **Two cores:** the effect runs in its own task, pinned to core 1 above the decoder (priority 6 vs 5), while the next frame decodes. Unpinned at a lower priority, the decoder kept pausing it and three effects got *slower*. The decoder is pinned to core 0 too (since the frame-length change below). Left unpinned, it sometimes ran on core 1 while the effect was idle. Handing over a frame then woke the effect, which took core 1 back in the middle of `xQueueSend`, and the decoder waited ~40 ms for a core. That lost one frame in two (edges 11 fps instead of 15; `decoder_queue_send` showed it).
  - **Only the visible disc** (`disc=0` turns it off): effects skip the corners the round glass hides, 18–24% less effect time for every effect.
  - **Straight to the panel** (`direct=0` turns it off): the frame goes out in 16-row bands through LVGL's own draw buffers, each band only as wide as the disc and split around the two labels, which LVGL redraws over the live frame. With the first two changes in, this only mattered for edges (13.9 → 14.4 fps), but it also means every effect pass reaches the glass.
  - `fps_shown` counts effect passes. Labels and image checked by eye on the Watcher: look right.
- **Lower levels (2026-11-20), after all 7 effects reached the camera's rate:**
  - **PSRAM is slow through the cache:** `mem.bw` showed memcpy 21.5 MB/s and memset 33 MB/s on the 80 MHz octal bus. 64-byte data-cache lines (`sdkconfig.defaults`, same 32 KB) raised them to 30.2 and 46.3 MB/s: decode −4 ms, effects −4 ms. A 64 KB cache added nothing more and costs 32 KB of internal RAM. Unchanged: DOOM (50.6 fps), plasma, particles, LCD fills, `cpu.int`, and Hey Rock inference (`wake.custom`, 2.30–2.45 ms on 32-byte lines vs 2.35–2.46 ms, 3 runs each).
  - **JPEG decoder:** Espressif's `esp_new_jpeg` 1.0.2 (already in the build for esp-dl) decodes 416 px in 35.2 ms vs 40.3 ms for Seeed's, 480 px in 49.2 vs 55.2 ms. Its block mode (16 rows into internal RAM, then copied) was no faster, so decode time is mostly arithmetic, not PSRAM writes. Both decoders define `jpeg_dec_*`, so `main/rename_syms.sh` links a copy of Espressif's with every symbol prefixed `lab_` (`main/jpeg_new.c`). Not in the default build: linked, it costs ~7 KB of internal RAM (127 → 120.7 KB free after boot). Since the camera's frame length was shortened, decoding is what limits the light effects (~21.4 fps), so it should now raise their frame rate; not measured yet. Build with `LAB_NEW_JPEG=1`, then `toy.mirror decoder=1` (block mode `decoder=2`). Its colours haven't been compared with Seeed's decoder.
  - **The camera's 14.6 fps was the sensor's own frame timing, and Camera FX now shortens it.**
    - **Confirmed by reading the sensor:** the Himax firmware already has `AT+GETREG` / `AT+SETREG` for camera-sensor registers, and runs them between frames. `toy.mirror` reads the OV5647's timing back each run (`sensor_regs`). The init table (`OV5647_mipi_2lane_1296x972.i`) sets the line length to 2700 and leaves the frame length (VTS, 0x380e/f) at 1968 lines. With the 78.3 MHz pixel clock that's 14.7 fps, as measured (14.73).
    - **Shorter frames:** Camera FX sets 1350 lines for the run (21.5 fps) and puts 1968 back at the end, so face ID and the other toys keep stock timing. No Himax re-flash needed. An ESP32 reset mid-run also restores it: the ESP32's boot resets the Himax (checked with a hard reset during a 1100-line run).
    - **Frame lengths tried** (416 px, frames the Himax sent per second):

      | Frame length (lines) | Sensor rate | Frames sent |
      |---|---|---|
      | 984 | 29.7 fps | 14.9 fps (every 2nd frame) |
      | 1040 | 27.9 fps | 18.6 fps (some dropped) |
      | 1100 | 26.4 fps | 26.2 fps |
      | 1230 | 23.6 fps | 23.6 fps |
      | 1350 | 21.5 fps | 21.5 fps |

      Below ~1040 lines the blanking between frames is too short for the Himax to re-arm its single-shot capture in time.
    - **Why 1350:** it is about what the ESP32 decodes (~45 ms a frame). In 16 runs the chip sent 21.2–21.6 fps and the light effects lost 0–1 frames. Shorter lengths gained nothing reliable on screen: at 1230 lines, mirror gave 22.2 fps once and 17.4 once, with frames reaching the decoder unevenly. That unevenness is on the ESP32 side; the Himax sent evenly.
    - **On screen, stock → 1350 lines** (416 px, 2 runs each):

      | Effect / mode | Stock | 1350 lines |
      |---|---|---|
      | mirror, thermal, pixels | 14.7 fps | 21.0–21.4 fps |
      | trails | 14.6 fps | 20.2–20.7 fps |
      | motion | 14.7 fps | 19.2–19.3 fps |
      | pop art | 14.7 fps | 18.8–19.0 fps |
      | edges | 14.6 fps | 15.0–15.1 fps (the effect itself takes 57 ms) |
      | 480 px | 14.7 fps | 16.4–17.3 fps |

    - **Cost:** auto-exposure can't expose longer than about the frame length. It was already at its maximum indoors (1964 of 1968 lines), so with 1350 lines (68%) it raises the gain instead: a noisier picture in dim light. Once the gain is at its ceiling (248, reached in the evening runs even at stock timing), the picture gets darker instead. Checked by eye on the Watcher in dim indoor light (2026-11-20): looks fine next to stock timing.
    - **A/B:** `toy.mirror vts=1968` runs stock timing; any other value forces that frame length (and fails the run if it can't be set). With the default, a failed register read leaves the timing alone and adds a note. Restoring reads the value back, with one retry. Leaving Camera FX now takes 0.56–0.74 s (stop, register reads, restore).
    - **Also tried, didn't help:** raising the SSCMA client's receive tasks above the decoder and effect. Frames arrived more evenly, but mirror fell to 15.6 fps. That was measured before the decoder was pinned, so it may come out differently now.
    - **New diagnostics in `toy.mirror`:**
      - `arrival_gap_ms_hist`: gaps between frames as they reach the ESP32.
      - `frames_replaced`: frames that arrived before the decoder took the previous one.
      - `frame_age_when_taken`, `decoder_waits_in_next`, `decoder_queue_send`.
  - With the face firmware, raw sampling (`AT+SAMPLE`) at sensor option 0 gives 480×480, not 240 (checked fresh after boot and after a 416 px run). The model-mode toys at option 0 still get 240 px frames (Visitor log snapshots).
- **Since 2026-11-20 the Himax runs the face firmware** (`himax/face-fw/`), which adds `AT+FACE`. Its models overwrote slots 1 and 2: SCRFD (face detection) is at 0x400000 and MobileFaceNet at 0x510000, which runs over the pet model's start at 0x600000. Gesture (3, 0x800000) and Person (4, 0xA00000) are intact, both ~14 results/s. Model 4 is now the default (`LAB_HIMAX_DEFAULT_MODEL`) for the camera, eyes, Body Pong and the visitor log. It exists in the stock layout too, so nothing changes if the stock firmware goes back on. The chip's model names are stale (slot 2 still says "Pet Detection"); go by address.
- **DOOM's WAD** lives in its own partition, `doomwad` at 0x1000000 (16 MB). Flash it with `tools/lab.sh flash PORT --doom`; it needs WCH's driver (stub mode). The WAD stays outside the project in `~/esp/watcher-lab-assets/doom1.wad` and is checked against the shareware v1.9 MD5. The cache can't map flash above 16 MB on this quad-flash setup, so DOOM reads lumps with `esp_partition_read` (first launch: 827 reads, 0.54 s waiting in total).
- **Audio caveat (Burn-in):** with the 30 ms I2S ring, a flash erase (Wi-Fi writes calibration data to NVS when it starts) stalls longer than the ring, so a few audio blocks drop. The walkie-talkie should avoid flash writes while streaming audio, or try `CONFIG_SPI_FLASH_AUTO_SUSPEND`.

## Quick start

All commands run from `watcher-lab/`.

**Try the dashboard now, using the simulator:**

```bash
tools/lab.sh console --to sim
```

Then open http://localhost:8800 and press **Connect**. Every number shown is invented, and the dashboard says so.

**Run the real firmware in QEMU** (functional checks):

```bash
tools/lab.sh qemu
```

```bash
tools/.venv/bin/python tools/labctl.py --to qemu suite
```

You can also open the dashboard against QEMU with `tools/lab.sh console --to qemu`.

**On real hardware:**

```bash
tools/lab.sh flash /dev/cu.usbmodemXXXX
```

```bash
tools/lab.sh console --to /dev/cu.usbmodemXXXX
```

Alternatively, open `console/index.html` from the bridge in Chrome and choose **Web Serial**. That talks to the Watcher directly, with no bridge.

The first `flash` of each device saves `backups/<MAC>/nvsfactory.bin` before writing anything, reading it twice and comparing the two. It stops if they differ or the backup is blank. `nvsfactory` holds the device's identity and SenseCraft credentials. The lab's partition table keeps it untouched at 0x9000 and never opens it. `--full-backup` also saves the low 16 MB. There is **no full 32 MB backup**: the ROM loader can't read above 16 MB.

## Layout

```
protocol/   PROTOCOL.md (WLP v1), catalog.json (the single test list: firmware embeds it, simulator loads it)
firmware/   ESP-IDF 5.5 project on Seeed's sensecap-watcher BSP (referenced in ../SenseCAP-Watcher-Firmware, not copied)
  main/       lab_proto (framing), lab_registry (catalog, runner), tests_*, lab_ui_port (UI wiring, knob/button)
  components/ esp_codec_dev 1.5.11 (vendored, 1-line patch), empty rlottie stand-in
  patches/   sensecap-watcher-bsp.patch: watcher-lab's edits to Seeed's BSP in ../SenseCAP-Watcher-Firmware
             (LCD clock override, I2S DMA ring size, I2S and panel-IO handle accessors). After a fresh clone:
             git -C ../SenseCAP-Watcher-Firmware apply ../watcher-lab/firmware/patches/sensecap-watcher-bsp.patch
ui/         on-device app (LVGL 8.4), shared by the firmware and the emulator; ui_port.h = platform hooks
emulator/   WebAssembly build of ui/ (emu_main.c, emu_port.c) + web/ (device drawing, input, backend glue)
console/    dashboard (vanilla JS, no build step): bridge WebSocket or Web Serial
tools/      lab.sh (build/qemu/flash/console), bridge.py, labsim.py, labctl.py, wlp.py (client), idf-env.sh
himax/      vela_bench.py, models/ (Himax and Seeed int8 TFLite models + Himax Vela config), RESULTS.md
reports/    suite reports (JSON + Markdown)
```

## Wake word

The firmware packs five Espressif WakeNet models (esp-sr 2.6.2) into a 4 MB `model` partition: `wn9_hiesp`, `wn10_hiesp`, `wn9_jarvis_tts`, `wn9_computer_tts` and `wn9_heywillow_tts`. Every test takes a `word` argument to pick one. All use detection mode `DET_MODE_95`, and WakeNet gets the **raw single-mic signal** with no AFE noise suppression or AGC, so the results are a worst case.

| Test | What it measures |
|---|---|
| `wake.models` | Per-model wake word, threshold, frame size (512 samples = 32 ms) and memory. Also runs in QEMU. |
| `wake.eval` | Runs WakeNet over a clip uploaded by the host. Reports whether and where it triggered, and per-frame compute time. |
| `wake.word` | Live mic. Detections with delay from speech onset (crude energy onset), per-frame compute avg/p99/max, CPU load on one core, model memory, detections/hour. With nobody saying the word, detections/hour is the false-accept rate. |

**Memory numbers from QEMU** (`wake.models`; allocations are deterministic, so they should match hardware): each WakeNet9 model takes 312–315 KB PSRAM + 19 KB internal SRAM. Espressif publishes 324 KB / 16 KB. WakeNet10 is hardware only.

**Corpus scoring:**
- `tools/wake_corpus.py` builds `corpus/` from macOS's built-in voices: 29 English voices × 4 wake words × 2 speaking rates, plus 155 negative or near-miss phrases ("Hi everyone", "jar of honey", "Okay Google"). Every clip comes clean and with white noise at 10 dB SNR, 774 clips in total. **It's synthetic speech**, so use it to compare models and catch regressions, not to predict accuracy on real voices.
- `labctl.py --to <port> wake-eval --word wn9_hiesp` uploads each clip, runs `wake.eval`, and writes a report: recall, false accepts, false accepts per hour of negative audio, and median detection delay after the end of speech.
  - **It's slow.** Each ~2.5 s clip is about 107 KB of base64: ~10 s at 115200 baud, so the full corpus takes over two hours per model. Use `--baud 921600` (about 8× faster, if the Watcher's USB-UART bridge holds it) and start with `--limit 40 --condition clean`.
  - The corpus is regenerable (51 MB, about 8 minutes). The macOS voices' pronunciation of the wake words hasn't been checked by ear.
- To change which models are packed, edit the `CONFIG_SR_WN_*` lines in `firmware/sdkconfig.defaults`. `lab.sh build` regenerates its sdkconfig when the defaults change.
- The dashboard's **Wake word on a clip** test can record 2.5 s from your computer's mic, or take any audio file, convert it to 16 kHz mono, upload it and run it.

## Custom wake word and face ID

**"Hey Rock"** uses [microWakeWord](https://github.com/OHF-Voice/micro-wake-word). Training happens on this Mac (`training/`); the ESP32 runs the result with TFLite Micro.

- **Runtime (`firmware/main/mww.cc`):** a port of ESPHome's `micro_wake_word` component.
  - The same front end: 40 features, 30 ms window, 10 ms step, ESPHome's noise reduction and gain settings.
  - The same int8 scaling, stride buffering, sliding-window decision, and 100-slice warm-up.
- **Validated before "Hey Rock" exists:** the official ESPHome "Hey Jarvis" model is compiled in as `mww_hey_jarvis`.
- **Runs under QEMU**, unlike esp-sr: TFLite Micro + esp-nn avoid the FPU instruction QEMU lacks. So `wake.custom_eval` gives exact accept/reject decisions on corpus clips before hardware arrives.
- **Corpus:** `tools/wake_corpus.py` has "Hey Rock" and "Hey Jarvis" positives, plus 10 "Hey Rock" near-misses ("Hey Rob", "Hey Rocky", "rock music"…).
- **Port check (2026-11-16):** `training/compare_host_qemu.py` ran 20 clips through microWakeWord's own host inference (TFLite on the Mac) and through the firmware in QEMU.
  - 17 of 20 max-probabilities agree within 0.04, most of them identically.
  - The detect/reject decision agrees on all 20.
  - Two clips differ (host 0.78 vs device 0.00, and 0.03 vs 0.00), both below the cutoff. The likely cause is integer vs float feature scaling; this isn't investigated.
- **"Hey Jarvis" baseline in QEMU** (official ESPHome model, macOS synthetic voices, clean clips): 33/70 detected (47%), 0 false accepts in 56 negatives (partial run; log in `reports/`). The model was trained on Piper voices, so macOS voices are a hard, out-of-distribution test. Expect real voices to differ.
- **Near-misses matter:** "Hey Doc" scores 0.93–0.97 against "Hey Jarvis", right at its 0.97 cutoff. That's why "Hey Rock" training adds Piper near-miss negatives.

**Face ID** runs detection and the 128-d embedding on the Himax NPU (SCRFD + MobileFaceNet); the ESP32 stores enrolled faces in NVS and matches by cosine similarity (threshold 0.30).

- **Himax side:** `himax/face-fw/` holds the built firmware, its provenance, and flash/restore steps.
- **ESP32 side:** `face.enroll` (5 good single-face captures, averaged), `face.id` (live names on the camera view), and `face.db` (list with pairwise similarity, merge, forget all, and rename: `face.db action=rename from="Person 1" to=Alex`, done 2026-11-21).
  - Enrolling a face that is already known (cosine ≥ 0.55, `FACE_SAME_PERSON`) without a name adds the captures to that profile, weighted by sample count. Before this, six on-device enrolments of one person became Person 1–6 (0.63–0.92 apart) and `face.id` flipped between them; `face.db merge` folded them into one 30-capture profile.
- **SPI client:** the lab vendors Seeed's `sscma_client` with their open PR #70 applied (`firmware/components/sscma_client/`), for the larger face-mode replies.

## Things learned while building this (worth knowing on hardware day)

1. **Seeed's BSP has a latent bug on ESP-IDF ≥ 5.3.** The board code uses the legacy I2C driver, but the esp_codec_dev 1.2.0 version it pins switches to the new driver on 5.3+. ESP-IDF then aborts at boot with `CONFLICT! driver_ng is not allowed to be used with this old driver`. QEMU caught this. Seeed's own examples compile on 5.5, and they link the same pair, so they would very likely abort the same way (not run here).
   - **Fix used here:** vendor esp_codec_dev 1.5.11 and set `CODEC_I2C_BACKWARD_COMPATIBLE=y`.
   - **Why it matters:** esp-sr (wake word) and esp-dl (face recognition) both need ESP-IDF ≥ 5.3, so this fix is required for the end goal.
2. **Spaces in paths break the link.** Seeed's rlottie component passes an unquoted linker flag, and this folder is named "SenseCAP Watcher". The lab replaces rlottie with an empty component and builds into `~/esp/watcher-lab-build/`.
3. **QEMU (Espressif's fork, ESP32-S3) limits:**
   - Images of 16 MB at most. The lab builds a separate 16 MB variant.
   - No octal PSRAM. The QEMU build uses **quad** PSRAM instead (`-m 4M`), which QEMU does emulate.
   - No ADC: esp_adc's startup calibration spins forever, so the QEMU build link-wraps it to a no-op.
   - No radios, I2S, LCD or Himax.
   - It is good at catching crashes, races and protocol bugs. It found two: the I2C conflict above, and a "busy" race in the test runner.
   - **Run it single-threaded** (`-accel tcg,thread=single`, which `lab.sh qemu` does). With one host thread per emulated core, FreeRTOS spinlocks occasionally broke under serial load (`assert lock->count == 0`, then a reboot). That points at non-atomic emulation of the S3's compare-and-swap. It's based on one crash and one clean run. If the same assert ever shows up on hardware, it's a real firmware bug to chase.
   - **esp-sr can't run inference.** Its kernels use the FPU instruction `recip0.s`, which this QEMU (esp_develop 9.2.2, Apr 2026) doesn't implement (IllegalInstruction). WakeNet9 models still *load*, so `wake.models` runs. Loading WakeNet10 got stuck polling the AES peripheral (diagnosed from sampled program counters), so it's skipped under QEMU. If it hangs on hardware too, investigate there.
   - QEMU paces serial at the emulated 115200 baud (~11 KB/s), so uploading audio is slow there.
   - QEMU's serial port serves **one client at a time**. Close the dashboard bridge before using `labctl.py --to qemu`, and vice versa. A leftover client makes new connections hang.
4. **Serial bandwidth decides camera frame rate.** One ~80 KB JPEG takes about 9 s at 115200 baud. WLP has a `baud` op (up to 2 Mbaud), and the dashboard and CLI follow the switch. Whether the Watcher's USB-UART bridge holds 2 Mbaud for long streams is unverified (esptool uses that rate for flashing).
5. **Unverified assumptions that hardware will settle:**
   - SSCMA box x/y is the centre, not the top-left corner. The [AT protocol doc](https://github.com/Seeed-Studio/SSCMA-Micro/blob/main/docs/protocol/at-protocol-en_US.md) doesn't say. The firmware converts `[x,y,w,h,score,target]` arrays to objects and takes image size from the decoded JPEG; `perf = [pre, run, post] ms` is documented.
   - The 7-bit I2C addresses expected by `io.i2c_scan`.
   - The audio loopback latency method.

## Next steps

- **On hardware day:**
  1. Run `tools/lab.sh flash`.
  2. Run the full suite with `labctl.py suite --include-streams`.
  3. Fix whatever the hardware-only tests turn up (everything except the SoC tests, `wake.models`, `wake.custom_eval` and `face.db`).
  4. Compare `himax.invoke` against `himax/RESULTS.md`.
- **Wake word:** see "Wake word" above. On hardware day, run `wake.models`, then `labctl.py wake-eval` for each model, then `wake.word` live.
- **Wake-word background:**
  - esp-sr WakeNet9 runs on the S3. Espressif's [benchmark](https://docs.espressif.com/projects/esp-sr/en/latest/esp32s3/benchmark/README.html) gives about 3 ms per 32 ms frame and ~324 KB PSRAM, measured on a 2-mic board.
  - Free words include "Hi ESP", "Jarvis" and "Computer" ([esp-sr](https://github.com/espressif/esp-sr), [issue #88](https://github.com/espressif/esp-sr/issues/88)). esp-sr's licence restricts it to Espressif chips.
  - For a custom word, the lab now uses [microWakeWord](https://github.com/OHF-Voice/micro-wake-word) (see "Custom wake word and face ID" above).
- **Face ID:** path A (everything on the Himax NPU). The face firmware went on 2026-11-20 and recognition works on-device. Next: name the profile, check that a second person stays separate, and tune the 0.30 threshold (`himax/face-fw/README.md`).
- **Optional:** Corstone-300 FVP (needs Docker) for cycle-level Himax emulation.
