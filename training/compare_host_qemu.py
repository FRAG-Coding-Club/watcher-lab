"""Cross-check the on-device microWakeWord port against microWakeWord's own host inference.

For each clip: max probability from the reference (TFLite on the Mac, microwakeword.inference) vs
max probability from the firmware (wake.custom_eval, in QEMU or on a Watcher). Matching numbers
mean the port (features, int8 scaling, streaming) and the emulated maths reproduce the reference.

  ~/esp/watcher-lab-training/venv-mww/bin/python training/compare_host_qemu.py \
      --model firmware/models/hey_jarvis.tflite --word mww_hey_jarvis --to qemu --n 20
"""
import argparse
import json
import pathlib
import random
import sys
import wave

import numpy as np

LAB = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(LAB / "tools"))
from wlp import Client, open_transport  # noqa: E402
from microwakeword.inference import Model  # noqa: E402

ap = argparse.ArgumentParser()
ap.add_argument("--model", required=True)
ap.add_argument("--word", required=True)
ap.add_argument("--to", default="qemu")
ap.add_argument("--n", type=int, default=20)
a = ap.parse_args()

manifest = json.loads((LAB / "corpus/manifest.json").read_text())
clean = [c for c in manifest["clips"] if c["condition"] == "clean"]
pos = [c for c in clean if a.word in c.get("models", [])]
neg = [c for c in clean if c["label"] == "negative"]
random.Random(0).shuffle(pos)
random.Random(1).shuffle(neg)
clips = pos[: a.n // 2] + neg[: a.n - a.n // 2]

ref = Model(str(LAB / a.model) if not pathlib.Path(a.model).is_absolute() else a.model)
dev = Client(open_transport(a.to))
dev.hello()
rows = []
for c in clips:
    with wave.open(str(LAB / "corpus" / c["file"])) as w:
        pcm = w.readframes(w.getnframes())
    host = float(np.max(ref.predict_clip(np.frombuffer(pcm, dtype=np.int16), step_ms=10)))
    dev.upload(pcm)
    dev.sync()
    r = dev.run("wake.custom_eval", {"word": a.word}, timeout=300).result
    m = {x["name"]: x["value"] for x in r["metrics"]}
    rows.append((c["file"], host, m.get("max_probability"), bool(m.get("detected"))))
    print(f"{c['file'][:52]:<52} host {host:.3f}  device {m.get('max_probability'):.3f}  detected={bool(m.get('detected'))}", flush=True)

diffs = [abs(h - d) for _, h, d, _ in rows]
print(f"\nmax |host - device| = {max(diffs):.3f}, mean = {sum(diffs) / len(diffs):.4f} over {len(rows)} clips")
print("Note: device probabilities are uint8 (steps of 1/255) and the device's integer feature scaling "
      "differs from the host's float path by rounding, so small differences are expected.")
