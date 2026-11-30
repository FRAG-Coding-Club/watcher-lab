"""Score one or more microWakeWord models on the macOS-voice corpus, grouped by phrase type.

  ~/esp/watcher-lab-training/venv-mww/bin/python training/compare_models.py \\
      v1=~/esp/watcher-lab-training/model_v1/hey_rock.tflite v2=firmware/models/hey_rock.tflite

Runs on the Mac with microWakeWord's reference runtime. Its decisions matched the firmware's under
QEMU (training/compare_host_qemu.py), so this is a quick comparison; `labctl.py wake-eval` on QEMU is
the authoritative check. Detection rule = the firmware's: mean of the last 5 probabilities >= cutoff.
"""
import json
import pathlib
import re
import sys
import wave

import numpy as np
from microwakeword.inference import Model

LAB = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
TRAINED_NEAR = None
try:  # phrase lists from the near-miss generator (not importable as a module: it runs on import)
    src = (LAB / "training" / "make_nearmiss.py").read_text()
    ns = {}
    exec(src[src.index("PHRASES = ["):src.index("ap = argparse")], ns)  # noqa: S102 - our own file
    TRAINED_NEAR, HELD_OUT = ns["PHRASES"], ns["HELD_OUT"]
except Exception:  # noqa: BLE001
    TRAINED_NEAR, HELD_OUT = [], []
WINDOW = 5
CUTOFFS = [0.5, 0.7, 0.8, 0.9, 0.95, 0.97, 0.99]


def norm(t):
    return re.sub(r"[^a-z0-9]+", " ", t.lower()).strip()


def group(clip):
    if "mww_hey_rock" in clip.get("models", []):
        return "hey rock (positive)"
    if clip["label"] != "negative":
        return None
    t = norm(clip["text"])
    if "grok" in t:
        return "hey grok"
    if t in {norm(x) for x in HELD_OUT}:
        return "near-miss, held out of training"
    if t in {norm(x) for x in TRAINED_NEAR}:
        return "near-miss, in training"
    return "other phrases (not in training)"


models = dict(arg.split("=", 1) for arg in sys.argv[1:])
manifest = json.loads((LAB / "corpus" / "manifest.json").read_text())
clips = [c for c in manifest["clips"] if c["condition"] == "clean" and group(c)]
scores = {}
for name, path in models.items():
    m = Model(str(pathlib.Path(path).expanduser()))
    scores[name] = []
    for c in clips:
        with wave.open(str(LAB / "corpus" / c["file"])) as w:
            pcm = np.frombuffer(w.readframes(w.getnframes()), dtype=np.int16)
        p = np.asarray(m.predict_clip(pcm, step_ms=10), dtype=np.float32)
        win = np.convolve(p, np.ones(WINDOW) / WINDOW, mode="valid") if len(p) >= WINDOW else p
        scores[name].append(float(win.max()) if len(win) else 0.0)
    print(f"scored {len(clips)} clips with {name}", file=sys.stderr)

groups = sorted({group(c) for c in clips}, key=lambda g: (g != "hey rock (positive)", g))
for cut in (0.9, 0.97):
    print(f"\n### Cutoff {cut}: triggered / clips (higher is better only for the positive row)\n")
    print("| Group | " + " | ".join(models) + " |")
    print("|---|" + "---|" * len(models))
    for g in groups:
        idx = [i for i, c in enumerate(clips) if group(c) == g]
        cells = [f"{sum(scores[n][i] >= cut for i in idx)}/{len(idx)}" for n in models]
        print(f"| {g} | " + " | ".join(cells) + " |")

print("\n### Recall vs false accepts on all negatives, by cutoff\n")
print("| Cutoff | " + " | ".join(f"{n} recall | {n} false accepts" for n in models) + " |")
print("|---|" + "---|---|" * len(models))
pos = [i for i, c in enumerate(clips) if group(c) == "hey rock (positive)"]
neg = [i for i, c in enumerate(clips) if group(c) != "hey rock (positive)"]
for cut in CUTOFFS:
    cells = []
    for n in models:
        cells += [f"{sum(scores[n][i] >= cut for i in pos)}/{len(pos)}", f"{sum(scores[n][i] >= cut for i in neg)}/{len(neg)}"]
    print(f"| {cut} | " + " | ".join(cells) + " |")
