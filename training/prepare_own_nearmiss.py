"""Your own near-miss phrases ("Hey Grok", "Hey Rob", ...) as training NEGATIVES.

  venv-mww/bin/python prepare_own_nearmiss.py --recordings <lab>/training/recordings/nearmiss --root ~/esp/watcher-lab-training

Each recording must contain NO "hey rock". Phrase boundaries don't matter, so nothing is cut out by hand:
a 1.5 s window slides along the audio in 100 ms steps. Every window that ends in or just after speech
becomes a negative, which covers every moment the model would decide at. Silent windows are skipped,
because the standard negative sets already cover silence.

The last ~25% of each recording (or --holdout-range), split at quiet points, is held out of training
and written to real/nearmiss_heldout/<name>.wav. Stream it through a model to test it on phrases it never saw
(see the README).
"""
import argparse
import random
import shutil
import subprocess
from pathlib import Path

import numpy as np
import soundfile as sf

ap = argparse.ArgumentParser()
ap.add_argument("--recordings", required=True)
ap.add_argument("--root", required=True)
ap.add_argument("--total", type=int, default=1500, help="augmented negatives to write")
ap.add_argument("--holdout", type=float, default=0.25, help="fraction of each recording kept for testing (its end)")
ap.add_argument("--holdout-range", type=float, nargs=2, metavar=("START_S", "END_S"),
                help="hold out this stretch instead (snapped to quiet points); pick one where the current model misfires")
a = ap.parse_args()
ROOT = Path(a.root).expanduser()
REAL = ROOT / "real"
FS = 16000
WIN, HOP = int(1.5 * FS), int(0.1 * FS)


def frame_db(x):
    hop = FS // 100
    n = len(x) // hop
    rms = np.sqrt(np.mean(x[: n * hop].reshape(n, hop) ** 2, axis=1) + 1e-12)
    return np.convolve(20 * np.log10(rms), np.ones(5) / 5, mode="same")


recs = sorted(p for p in Path(a.recordings).expanduser().iterdir()
              if p.suffix.lower() in (".m4a", ".wav", ".caf", ".mp3", ".aiff", ".aif"))
if not recs:
    raise SystemExit(f"No recordings in {a.recordings}")
held_dir = REAL / "nearmiss_heldout"
shutil.rmtree(held_dir, ignore_errors=True)
held_dir.mkdir(parents=True)
windows = []
for r in recs:
    wav = REAL / "converted" / f"nearmiss_{r.stem}.wav"
    wav.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(["afconvert", "-f", "WAVE", "-d", f"LEI16@{FS}", "-c", "1", str(r), str(wav)], check=True)
    x, _ = sf.read(str(wav), dtype="float32")
    db = frame_db(x)
    thr = np.percentile(db, 30) + max(6.0, (np.percentile(db, 99) - np.percentile(db, 30)) * 0.3)
    def quiet_near(t_s, radius_s):
        """Sample index of the quietest 10 ms frame within radius_s of t_s."""
        c = int(t_s * 100)
        lo, hi = max(0, c - int(radius_s * 100)), min(len(db), c + int(radius_s * 100) + 1)
        return (lo + int(np.argmin(db[lo:hi]))) * (FS // 100)

    if a.holdout_range:
        h0, h1 = quiet_near(a.holdout_range[0], 0.5), quiet_near(a.holdout_range[1], 0.5)
    else:
        h0, h1 = quiet_near(len(x) / FS * (1 - a.holdout), 2.0), len(x)
    sf.write(str(held_dir / f"{r.stem}.wav"), x[h0:h1], FS, subtype="PCM_16")
    n0 = len(windows)
    for part in (x[:h0], x[h1:]):  # windows never straddle the held-out stretch
        pdb = frame_db(part) if len(part) >= FS // 100 else np.array([])
        for end in range(WIN // 3, len(part) + 1, HOP):
            tail = pdb[max(0, end // 160 - 100): end // 160]  # the last 1 s before the window's end
            if len(tail) and (tail > thr).any():
                windows.append(part[max(0, end - WIN): end])
    print(f"{r.name}: {len(x) / FS:.1f} s -> {len(windows) - n0} training windows; "
          f"held out {h0 / FS:.1f}-{h1 / FS:.1f} s -> {held_dir / (r.stem + '.wav')}")

import librosa  # noqa: E402

out = ROOT / "nearmiss_own_samples"
shutil.rmtree(out, ignore_errors=True)
out.mkdir()
rng = random.Random(7)
per = max(1, round(a.total / len(windows)))
n = 0
for w in windows:
    for _ in range(per):
        y = w.copy()
        f = rng.uniform(0.9, 1.1)
        y = librosa.resample(y, orig_sr=FS, target_sr=int(FS / f))  # speed (and pitch) change
        semis = rng.uniform(-1.5, 1.5)
        if abs(semis) > 0.2:
            y = librosa.effects.pitch_shift(y, sr=FS, n_steps=semis)
        y = y * (10 ** (rng.uniform(-12, 6) / 20))
        peak = np.max(np.abs(y))
        if peak > 0.99:
            y = y * (0.99 / peak)
        sf.write(str(out / f"own_nm_{n:05d}.wav"), y.astype(np.float32), FS, subtype="PCM_16")
        n += 1
print(f"Wrote {n} own-voice near-miss negatives ({len(windows)} windows x {per}) to {out}")
