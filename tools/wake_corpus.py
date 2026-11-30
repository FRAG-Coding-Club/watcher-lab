#!/usr/bin/env python3
"""Build a synthetic wake-word test corpus with macOS's built-in voices (`say`).

  tools/.venv/bin/python tools/wake_corpus.py              # -> corpus/ (about 1-2 minutes)

Positives: each wake word spoken by every English system voice at two speaking rates.
Negatives: everyday and near-miss phrases ("Hi everyone", "jar of honey", ...) by the same voices.
Every clip is padded with 0.6 s of quiet on each side and also saved with white noise at 10 dB SNR.

This is SYNTHETIC speech. Rates measured on it tell you whether the pipeline works and how models
compare with each other, not how well they hear real people. Record yourself for that (dashboard).
"""
from __future__ import annotations

import json
import pathlib
import random
import re
import struct
import subprocess
import tempfile
import wave

ROOT = pathlib.Path(__file__).resolve().parent.parent
OUT = ROOT / "corpus"
FS = 16000
PAD_S = 0.6

# Phrase groups -> the esp-sr models they test. Spelling chosen so `say` pronounces it as expected.
GROUPS = {
    "hiesp": (["wn9_hiesp", "wn10_hiesp"], ["Hi, E. S. P.", "Hi E S P"]),
    "jarvis": (["wn9_jarvis_tts"], ["Jarvis", "Jarvis!"]),
    "computer": (["wn9_computer_tts"], ["Computer", "Computer!"]),
    "heywillow": (["wn9_heywillow_tts"], ["Hey Willow", "Hey, Willow"]),
    # The custom word. Test-only: the model is trained on a different TTS engine (Piper).
    "heyrock": (["mww_hey_rock"], ["Hey Rock", "Hey, Rock!"]),
    # Validates the microWakeWord runtime against the official ESPHome "Hey Jarvis" model.
    "heyjarvis": (["mww_hey_jarvis"], ["Hey Jarvis", "Hey, Jarvis"]),
}
NEGATIVES = [
    "Hi everyone", "Hey there, how are you doing", "Hi Steve", "Hello world", "It's a jar of honey",
    "I need to compute this", "Put it on my computer", "The willow tree is tall", "Hey Bill, low battery",
    "Okay Google", "Hey Siri", "What's the weather like today", "Pass the salt please",
    "The quick brown fox jumps over the lazy dog", "E S P N is on", "Harvest season starts soon",
    # near misses for "Hey Rock"
    "Hey Rob", "Hey Doc", "Hey Jock", "Hey, lock the door", "I like rock music", "Hey Rocky",
    "Hay rack", "Okay, rock on", "Hey Ron", "That rock is heavy",
    "Hey Grok", "Hey, Grok!",
    # Never in training (training/make_nearmiss.py HELD_OUT): "Hay rack", "Okay, rock on", "That rock is heavy"
]
NOVELTY = {"Bad", "Bahh", "Bells", "Boing", "Bubbles", "Cellos", "Wobble", "Jester", "Organ", "Superstar",
           "Good", "Trinoids", "Whisper", "Zarvox", "Albert", "Hysterical", "Deranged", "Pipe"}
RATES = [170, 215]


def english_voices() -> list[str]:
    out = subprocess.run(["say", "-v", "?"], capture_output=True, text=True).stdout
    voices = []
    for line in out.splitlines():
        m = re.match(r"^(.+?)\s+(en_[A-Z]{2})\s+#", line)
        if m and m.group(1).split()[0] not in NOVELTY:
            voices.append(m.group(1).strip())
    return voices


def tts(text: str, voice: str, rate: int) -> list[int]:
    with tempfile.TemporaryDirectory() as td:
        aiff, wav = pathlib.Path(td, "a.aiff"), pathlib.Path(td, "a.wav")
        subprocess.run(["say", "-v", voice, "-r", str(rate), "-o", str(aiff), text], check=True)
        subprocess.run(["afconvert", "-f", "WAVE", "-d", f"LEI16@{FS}", "-c", "1", str(aiff), str(wav)],
                       check=True, capture_output=True)
        with wave.open(str(wav)) as w:
            raw = w.readframes(w.getnframes())
    return list(struct.unpack(f"<{len(raw) // 2}h", raw))


def trim(s: list[int], thresh: int = 300) -> list[int]:
    idx = [i for i, v in enumerate(s) if abs(v) > thresh]
    return s[idx[0]: idx[-1] + 1] if idx else s


def write(path: pathlib.Path, samples: list[int]):
    path.parent.mkdir(parents=True, exist_ok=True)
    with wave.open(str(path), "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(FS)
        w.writeframes(struct.pack(f"<{len(samples)}h", *samples))


def make_variants(speech: list[int], rng: random.Random):
    pad = int(PAD_S * FS)
    clean = [int(rng.gauss(0, 15)) for _ in range(pad)] + speech + [int(rng.gauss(0, 15)) for _ in range(pad)]
    p_sig = sum(v * v for v in speech) / max(1, len(speech))
    sigma = (p_sig / 10 ** (10 / 10)) ** 0.5  # 10 dB SNR
    noisy = [max(-32768, min(32767, int(v + rng.gauss(0, sigma)))) for v in clean]
    end_ms = (pad + len(speech)) * 1000 / FS
    return {"clean": clean, "snr10": noisy}, PAD_S * 1000, end_ms


def main():
    rng = random.Random(1234)
    voices = english_voices()
    print(f"{len(voices)} English voices: {', '.join(voices)}")
    manifest = {"fs": FS, "synthetic": True, "voices": voices, "clips": []}
    for group, (models, phrases) in GROUPS.items():
        for i, v in enumerate(voices):
            for j, r in enumerate(RATES):
                add_clip(manifest, group, models, phrases[(i + j) % len(phrases)], v, r, rng)
    for i, text in enumerate(NEGATIVES):
        for v in voices[i % 3::3]:  # each negative phrase by a third of the voices
            add_clip(manifest, "negative", [], text, v, RATES[i % 2], rng)
    (OUT / "manifest.json").write_text(json.dumps(manifest, indent=1))
    pos = sum(1 for c in manifest["clips"] if c["label"] != "negative")
    print(f"Wrote {len(manifest['clips'])} clips ({pos} positive, {len(manifest['clips']) - pos} negative) to {OUT}")


def add_clip(manifest, label, models, text, voice, rate, rng):
    safe = re.sub(r"[^A-Za-z0-9]+", "_", f"{text}_{voice}_{rate}").strip("_")[:80]
    paths = {c: OUT / label / f"{safe}_{c}.wav" for c in ("clean", "snr10")}
    if all(p.exists() for p in paths.values()):  # incremental: keep clips from earlier runs
        with wave.open(str(paths["clean"])) as w:
            n = w.getnframes()
        start_ms, end_ms = PAD_S * 1000, (n - PAD_S * FS) * 1000 / FS
        for cond, path in paths.items():
            manifest["clips"].append({"file": str(path.relative_to(OUT)), "label": label, "models": models,
                                      "text": text, "voice": voice, "rate": rate, "condition": cond,
                                      "speech_start_ms": start_ms, "speech_end_ms": end_ms})
        return
    speech = trim(tts(text, voice, rate))
    variants, start_ms, end_ms = make_variants(speech, rng)
    for cond, samples in variants.items():
        path = paths[cond]
        write(path, samples)
        manifest["clips"].append({"file": str(path.relative_to(OUT)), "label": label, "models": models,
                                  "text": text, "voice": voice, "rate": rate, "condition": cond,
                                  "speech_start_ms": start_ms, "speech_end_ms": end_ms})
    print(f"  {label:<10} {text!r:<34} {voice} @{rate}")


if __name__ == "__main__":
    main()
