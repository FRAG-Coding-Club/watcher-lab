# Training "Hey Rock" (microWakeWord)

**The trained model and the recordings aren't in this repository:** they come from one person's voice. The results below describe that model. To make your own, put your recordings in `training/recordings/` (git-ignored) and follow the steps below. Run every command from the repository root.

**Status (2026-11-17): model v3 packaged (cutoff 0.80); results below.** It was trained only on your own voice: one recording, four takes of "hey rock". Synthetic voices are used only for near-miss negatives. Your own near-miss recording is in `recordings/nearmiss/`. Log: `~/esp/watcher-lab-training/train.log`.

## Run it

```bash
training/train_overnight.sh 2>&1 | tee ~/esp/watcher-lab-training/train.log
```

Each step leaves a `.done_<step>` marker in `~/esp/watcher-lab-training/`, so re-running continues where it stopped. Expect several hours on CPU; the main costs are feature building and 10,000 training steps. There's no published Apple-Silicon timing.

Steps:

1. **Positives from your recordings:** `prepare_real.py` takes every audio file in `training/recordings/` (git-ignored, never shared), converts it to 16 kHz and cuts out each "hey rock".
   - The cut starts 150 ms before the take and ends 40 ms after it, because microWakeWord aligns positives to the end of the window.
   - It writes `real/<name>_segments.png` so you can check the cuts.
   - It then makes about 1,000 variants: speed 0.85–1.15×, pitch ±2 semitones, gain −12…+6 dB.
   - Preview the cuts without generating anything: `prepare_real.py ... --analyse-only`.
2. **Near-miss negatives:** `make_nearmiss.py` uses Piper voices to say 37 phrases the model must ignore, 100 clips each.
   - The phrases include "Hey Grok", "Hey Rob", "Hey Rocky" and "I like rock music".
   - Computer voices are only ever used for negatives.
   - "Hay rack", "Okay, rock on" and "That rock is heavy" are held out for testing.
   - **2b. Your own near-misses:** `prepare_own_nearmiss.py` reads `recordings/nearmiss/`, where nothing may be "hey rock".
     - It slides a 1.5 s window along each recording in 100 ms steps.
     - It holds out the last 25%, or `NEARMISS_HOLDOUT="START END"` in seconds, as a test.
     - After adding recordings: `rm .done_own_nearmiss .done_features .done_train; rm -rf nearmiss_own_features trained_models/hey_rock`.
3. **Smoke run:** 60 positives and 200 steps, end to end, before the long run.
4. **Unpack and resample** the augmentation audio (AudioSet slice, FMA) to 16 kHz.
5. **Spectrogram features** with the notebook's augmentation: room impulse responses, background noise at −5…10 dB SNR, EQ, distortion, pitch.
6. **Training:** microWakeWord's MixedNet, configured as in the official notebook, plus the near-miss negatives (`nearmiss_samples/`, weight 3).
7. **Packaging:**
   - copies the model to `firmware/models/hey_rock.tflite`
   - writes `firmware/models/hey_rock.json` and `firmware/main/hey_rock_model.h`
   - the next firmware build then includes `mww_hey_rock`

## Recording through the Watcher's own mic (`wake.record`, added 2026-11-21)

The detector hears the Watcher's mic: quiet (speech around −50 dBFS), raw, with no AGC, through the enclosure. Takes recorded on the Mac sound different, so new positives should come from the Watcher. Keep the Mac takes as well, because mixing sources helps. The recorder uses the same read the detectors use (`bsp_get_feed_data`, 20 ms blocks). A reader task fills a 12 s ring in PSRAM, so sending a take over USB never stalls the mic.

```bash
tools/.venv/bin/python tools/labctl.py --to PORT record-wake --takes 20
```

- **Takes:** the Watcher's screen counts down 3-2-1, then lights up with "say "Hey Rock"". Each take is 3 s, starting 0.5 s before the prompt. Each take is saved as `recordings/watcher_hey_rock_<time>_takeNN.wav` the moment it arrives. The Mac prints the peak level and how far speech stood above the quiet part, and warns if a take clipped or was quiet.
- **Near-misses:** `record-wake --mode talk --seconds 120` records continuously into `recordings/nearmiss/watcher_talk_<time>.wav`. Talk normally and say near-misses ("Hey Grok", "hey Rob", "rock music"), but never "Hey Rock".
- **Held-out takes for measuring recall:** add `--holdout` to save into `heldout/<date>/` instead. Training never reads that folder. Record these on a different day from the training takes.
- **Ctrl-C** stops a session and keeps the takes already saved.
- The link switches to 2 Mbaud for the session and back to 115200 afterwards. At 2 Mbaud a take takes about 0.6 s to send.
- New folders get a `.gitignore` that excludes everything, like `recordings/`.
- **Mic gain:** the gain must be the same when you record and when the detector runs. Settle on it before collecting, and record again if it changes.
- **Started on the Watcher itself,** the test refuses, because the recordings are saved on the Mac.
- **Checked 2026-11-21:**
  - Two takes and 5 s of talk arrived with 0 dropped audio blocks.
  - Each take was 3.0 s, peak −20 to −29 dBFS, with speech 29–33 dB above the quiet part.
  - `prepare_real.py --analyse-only` found exactly one 0.7 s utterance per take, starting about 1.1 s after the prompt and ending about 0.7 s before the take does. A slower start would be cut off at the end, so react within about a second.
  - Those test recordings were deleted.

Suggested set for v4:
- 30–50 takes over 3 or more sessions: arm's length, 1 m and across the room, different speeds and volumes, some with music or TV on.
- 2–3 minutes of `talk`.
- About 10 `--holdout` takes from another day.
- Check the cuts with `prepare_real.py --analyse-only` first. A take where you said nothing, or stumbled, should be deleted rather than cut.

## Results

Three models have been trained. **v3 is packaged in the firmware, with cutoff 0.80.** v1 and v2 are kept in `~/esp/watcher-lab-training/model_v1/` and `model_v2/`.

| Model | Should fire on | Should ignore |
|---|---|---|
| v1 (2026-11-16) | your 4 takes | standard negative sets |
| v2 (2026-11-16) | same | + ~3,700 Piper-voice near-misses, 37 phrases incl. "Hey Grok" (`make_nearmiss.py`) |
| v3 (2026-11-17) | same | + your own near-miss recording (`recordings/nearmiss/`, `prepare_own_nearmiss.py`): ~1,600 windows, weight 5 |

**Your voice** is what matters. These are triggers when each recording is streamed through the model, at cutoff 0.90:

| Recording | v1 | v2 | v3 |
|---|---|---|---|
| Your near-misses, 15.4–21.2 s (**never trained on by any model**) | 1 (score 1.00) | 1 (0.93) | **0 (peak 0.37)** |
| Your near-misses, whole 30.6 s | 4 | 4 | 0 (v3 trained on all but the stretch above) |
| Your 4 "hey rock" takes (trained on by all three) | 4/4 | 4/4 | 4/4, lowest 0.90 → hence cutoff 0.80 |

**macOS voices (never trained on)**, cutoff 0.90. Run `training/compare_models.py v1=... v2=... v3=...` to reproduce:

| Group | v1 | v2 | v3 |
|---|---|---|---|
| "hey rock" (should fire) | 29/70 | 23/70 | 7/70 |
| "Hey Grok" | 14/23 | 13/23 | 3/23 |
| near-misses in Piper's training list | 16/94 | 11/94 | 2/94 |
| near-misses held out of all training | 4/35 | 4/35 | 1/35 |
| other phrases | 2/175 | 2/175 | 0/175 |

**What this means:**
- v2's computer-voice near-misses didn't carry over to new voices. Every positive was your voice and every near-miss was a computer voice, so the model could tell them apart by voice alone.
- v3 has your voice on both sides, which forces it to learn the word.
- **v3 is a personal wake word.** It mostly ignores other people saying "hey rock" (7/70 macOS voices). For an identity-gated walkie-talkie, that's arguably a feature.

**Still unmeasured:** how often v3 catches *new* takes of you saying "hey rock". All four takes were used in training. To measure it, record 10 or so fresh takes into a folder outside `recordings/` and stream them through the model as above.

## With only four takes

- **Too little data:** the model learns mostly your voice, in that room, at that distance.
  - Validation scores during training are optimistic, because variants of the same take land in both the training and validation splits.
  - The fix is more recordings: 20–50 takes over a few sessions, at different distances, speeds and moods, some across the room.
- **The real recall test** is a separate recording that is kept out of training. Put it somewhere other than `recordings/`.
- **The macOS-voice corpus below** will probably show low recall for a one-speaker model. That doesn't mean the model is broken. The number that matters from it is false accepts on the near-miss phrases.

## Afterwards: score it on audio it never saw

The test corpus uses macOS voices plus near-miss phrases:

```bash
tools/lab.sh build qemu
```

```bash
tools/.venv/bin/python tools/labctl.py --to qemu wake-eval --word mww_hey_rock
```

TFLite Micro runs in QEMU, so these accept/reject decisions are exactly what the chip computes (timings aren't). Then tune `probability_cutoff` in `firmware/main/hey_rock_model.h`; it starts at 0.90. Raising it trades misses for fewer false triggers. On hardware, `wake.custom` measures the false-accept rate in your room (leave it running while nobody says the word) and the real Invoke() time.

## Data and licences

| What | Size | Licence |
|---|---|---|
| Precomputed negative features (HF `kahrendt/microwakeword`: speech, no_speech, dinner_party, dinner_party_eval) | 5.7 GB | **CC-BY-NC-4.0** |
| AudioSet `bal_train09` slice (pinned HF revision) | 0.97 GB | YouTube-sourced, CC-BY 4.0 metadata |
| FMA extra-small | 0.18 GB | mixed CC |
| MIT room impulse responses | 8 MB | see dataset |
| Piper `en_US-libritts_r-medium` (ONNX) | 79 MB | MIT. Downloaded but **not used for training**, by request |

Because of the CC-BY-NC negative set, **the resulting model is for non-commercial use.**

## Pre-flight checks done (so the overnight run doesn't fail early)

- Piper (ONNX) was set up early on but is **not used**: training uses only your own recordings.
- microWakeWord + TensorFlow 2.21 import in 23 s on macOS arm64. The reported macOS import hang did not occur.
- Clips load, resample to 16 kHz and produce 59 × 40 features. This needed `datasets<4`: 4.x decodes audio through torchcodec/FFmpeg.

**Not yet exercised:** the augmentation step and training itself.
