# Watcher Lab Protocol (WLP v1)

One protocol for every backend: the real Watcher over USB serial, the firmware running in QEMU, and the Python simulator. The dashboard and CLI can't tell which one they're talking to, except through the `platform` field, which every response carries and the UI always shows.

## Framing

- Transport is a byte stream: the UART0 console over the Watcher's USB-to-serial bridge, QEMU's serial-over-TCP, or a TCP socket to the simulator.
- Each protocol message is **one line**: the prefix `WLP1 `, compact JSON, then `\n`.
- Lines without the prefix are device logs (`ESP_LOG*`, panics, boot ROM output). Hosts must show them as logs and never treat them as errors. That way ESP-IDF's own console output can share the wire.
- Host→device messages use the same prefix. The device ignores anything else it receives.
- Binary data (JPEG frames, PCM audio) goes as base64 in `blob` events, at most 3 KB of decoded data per line. That makes it ~33% larger, but log output can never corrupt it.
- Console baud: 115200 by default. Use the `baud` op to switch to 921600 or 2,000,000 once connected. At 115200 one ~80 KB camera JPEG takes about 9 s. At 2 Mbaud it takes about 0.5 s.

## Host → device

```json
{"id": 7, "op": "hello"}
{"id": 8, "op": "list"}
{"id": 9, "op": "run",  "test": "cpu.int", "args": {"iterations": 2000}}
{"id": 10, "op": "stop"}
{"id": 11, "op": "baud", "rate": 2000000}
{"id": 12, "op": "upload", "seq": 0, "n": 58, "b64": "..."}
```

- **`upload`** sends a 16 kHz mono PCM16 clip (max 15 s) into the device's clip slot, which `wake.eval` reads. Send 1.5 KB of raw audio per chunk, waiting for each response. `seq` 0 starts a new clip, and the chunk with `seq == n-1` completes it.
- **Chunks are idempotent.** Re-sending the previous `seq` (because its response was lost) replaces that chunk instead of appending it twice. Any other out-of-order `seq` gets the error `out-of-order chunk`; restart the clip from 0.
- **Argument types** in the catalog are `int` (with `min`/`max`), `choice` (with `choices`; unknown values fall back to the default) and `string` (free text, e.g. the name for `face.enroll`).

`id` is chosen by the host and echoed back in the matching response.

## Device → host

**Response** (exactly one per request):

```json
{"id": 7, "t": "res", "ok": true, "data": {...}}
{"id": 9, "t": "res", "ok": false, "err": "busy"}
```

**`hello` data:** `{"proto":1, "fw":"0.1.0", "platform":"hw"|"qemu"|"sim", "chip":"esp32s3", "cores":2, "cpu_mhz":240, "flash_mb":32, "psram_mb":8, "idf":"v5.5.6", "uptime_ms":...}`

**`list` data:** `{"tests":[TestDescriptor, ...]}`

```json
{"id": "cpu.int", "group": "cpu", "title": "Integer workload", "kind": "bench",
 "desc": "...", "needs": [], "args": {"iterations": {"type": "int", "default": 2000}},
 "available": true, "why_unavailable": null}
```

- `kind`: `check` (pass/fail), `bench` (numbers), `stream` (runs until stopped, emits events), or `demo` (visual/audible showpiece on the device).
- `needs`: hardware the test depends on, e.g. `["lcd"]`, `["himax"]`, `["mic", "speaker"]`, `["wifi"]`.
- `available`: false when the current platform lacks a dependency, e.g. any `lcd` test under QEMU.

**Events** (any number while a test runs):

```json
{"t": "evt", "kind": "progress", "test": "sd.rw", "pct": 40, "msg": "writing 4 MB"}
{"t": "evt", "kind": "series", "test": "mic.level", "name": "rms_dbfs", "v": [-42.1, -41.8]}
{"t": "evt", "kind": "spectrum", "test": "mic.spectrum", "bins": [..], "hz_per_bin": 31.25}
{"t": "evt", "kind": "boxes", "test": "himax.invoke", "w": 240, "h": 240, "boxes": [{"x":..,"y":..,"w":..,"h":..,"score":..,"target":..}]}
{"t": "blob", "test": "himax.camera", "stream": "jpeg", "frame": 12, "seq": 0, "n": 27, "mime": "image/jpeg", "b64": "..."}
```

Toybox events (each carries the full current state, so a dropped event can't leave the screen wrong):

```json
{"t": "evt", "kind": "stress", "test": "toy.stress", "t_s": 4, "temp_c": 43.9, "cpu0_mops": 51, "cpu1_mops": 58.1, "wifi_scans": 1, "wifi_aps": 20, "npu_fps": 12, "int_free_kb": 70, "audio_dropped": 0, "pct": 20}
{"t": "evt", "kind": "synth_ready", "test": "toy.theremin"}
{"t": "evt", "kind": "rps", "test": "toy.rps", "phase": "shoot", "beat": 3, "see": "rock", "see_score": 81, "you": "rock", "you_score": 81, "me": "paper", "outcome": -1}
{"t": "evt", "kind": "mirror", "test": "toy.mirror", "fx": 0, "sensor": 1}
{"t": "evt", "kind": "visit", "test": "toy.visitors", "ev": "arrive", "cls": "person", "n": 1, "t_s": 12.3, "id": 4, "now": {"cat": 0, "dog": 0, "person": 1}}
```

`toy.eyes` and `toy.pong` send plain `boxes` events (no images). `toy.theremin` is played from the UI through `ui_port_synth()`; `toy.doom` draws straight to the panel and takes the knob through `lab_ui_port_set_key_hook()`.

**Result** (when a test finishes or is stopped; comes after the `run` response):

```json
{"t": "result", "test": "cpu.int", "status": "pass", "platform": "qemu", "duration_ms": 812,
 "metrics": [{"name": "score", "value": 1234.5, "unit": "iter/s", "better": "higher"}],
 "notes": "...", "error": null}
```

- `status`: `pass`, `fail`, `skip` (unavailable), `error` (crashed or timed out), or `stopped`.
- **Metrics from `platform: "qemu"` or `"sim"` are not measurements.** QEMU isn't cycle-accurate, and the simulator invents its numbers. Consumers must label them that way. The dashboard and report generator do.

## Lost lines

On a serial link, dropped bytes can corrupt a line. The device ignores lines it can't parse and lines longer than its 8 KB buffer, and sends no response. Hosts treat a timeout on an idempotent request (`hello`, `list`, `upload`, `stop`) as a reason to resend it. Before retrying a `run`, they first send a bare newline plus `hello` to resynchronise. `wlp.py`'s `Client.sync()` does this.

## Flow

1. Host connects and sends `hello`. Anything before the first `WLP1` line is boot log.
2. Host sends `list`, then `run` requests one at a time. The device answers `busy` if a test is already running.
3. `stop` ends a running `stream` or `demo` test. The device then sends a `result` with `status: "stopped"`.
