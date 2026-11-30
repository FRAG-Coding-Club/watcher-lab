"""Near-miss NEGATIVES for "Hey Rock": phrases the model must ignore, spoken by Piper's LibriTTS voices.

  cd ~/esp/watcher-lab-training && PYTHONPATH=piper-sample-generator venv-psg/bin/python \\
      "<lab>/training/make_nearmiss.py" --root . [--per-phrase 100]

Synthetic voices are used ONLY for negatives (approved 2026-11-16). Positives stay real-voice only.

Held out for testing (never trained on, but in the macOS test corpus): "Hay rack", "Okay, rock on",
"That rock is heavy". Their false-accept rate in `labctl.py wake-eval` shows whether the model
generalises to near misses it hasn't seen, not just the ones listed here.
"""
import argparse
import re
import subprocess
import sys
from pathlib import Path

PHRASES = [
    # Explicitly requested: the other assistant's wake word.
    "Hey Grok", "Hey, Grok!", "Hey Grok, what's up", "Ask Grok", "Grok",
    # Same "hey" + a word that rhymes with or sounds like "rock"
    "Hey Rob", "Hey Ron", "Hey Rod", "Hey Doc", "Hey Jock", "Hey Brock", "Hey Croc", "Hey Hawk",
    "Hey Bach", "Hey Mark", "Hey Rick", "Hey Rook", "Hey Rex", "Hey Roku", "Hey Rocco", "Hey Rocky",
    "Hey Roger", "Hey Rachel", "Hey, rocket", "Hey, look", "Hey, wrong one",
    # "rock" without "hey", and "hey" without "rock"
    "Rock", "Rock on", "I like rock music", "Let's rock", "Hey", "Hey there", "Hey you",
    "Hey, lock the door", "They rock", "Hey Siri", "Hey Google", "Hey Jarvis",
]
HELD_OUT = ["Hay rack", "Okay, rock on", "That rock is heavy"]  # test-only, see docstring

ap = argparse.ArgumentParser()
ap.add_argument("--root", required=True)
ap.add_argument("--per-phrase", type=int, default=100)
a = ap.parse_args()
root = Path(a.root).expanduser().resolve()
out_root = root / "nearmiss_samples"
voice = root / "voices" / "en_US-libritts_r-medium.onnx"

seen = set()
for i, text in enumerate(PHRASES):
    slug = re.sub(r"[^a-z0-9]+", "_", text.lower()).strip("_")
    if slug in seen:  # "Hey Grok" / "Hey, Grok!" would share a folder
        slug += "_2"
    seen.add(slug)
    d = out_root / slug
    if d.exists() and len(list(d.glob("*.wav"))) >= a.per_phrase:
        continue
    d.mkdir(parents=True, exist_ok=True)
    print(f"[{i + 1}/{len(PHRASES)}] {text!r} -> {d.name}/", flush=True)
    subprocess.run([sys.executable, "-m", "piper_sample_generator", text, "--model", str(voice),
                    "--max-samples", str(a.per_phrase), "--output-dir", str(d),
                    "--length-scales", "0.8", "1.0", "1.2", "--noise-scales", "0.667", "0.98",
                    "--noise-scale-ws", "0.8"],
                   check=True, stdout=subprocess.DEVNULL)
n = len(list(out_root.glob("**/*.wav")))
print(f"{n} near-miss clips in {out_root} ({len(PHRASES)} phrases)")
