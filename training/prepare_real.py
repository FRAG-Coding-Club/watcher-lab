"""Turn your own "hey rock" recordings into training positives (no synthetic voices).

  venv-mww/bin/python prepare_real.py --recordings <dir> --root ~/esp/watcher-lab-training [--per-utterance N]

1. Converts every audio file in --recordings (m4a, wav, caf, mp3, aiff) to 16 kHz mono (afconvert).
2. Finds each utterance with an energy detector (a gap under 400 ms joins "hey" and "rock"); cuts
   150 ms before and 40 ms after, because microWakeWord aligns positives to the end of the window.
3. Saves the cut-outs to <root>/real/utterances/ plus a waveform PNG marking what was cut.
4. Writes N variants per utterance to <root>/generated_samples/: speed 0.85-1.15x, pitch +-2 semitones,
   gain -12..+6 dB, 0-250 ms of lead-in. The training pipeline then adds real room echo and
   background noise (MIT RIRs, AudioSet, FMA).

With few recordings, the model will mostly learn *your* voice, and validation scores are optimistic:
variants of the same utterance land in both the training and validation splits.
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
ap.add_argument("--per-utterance", type=int, default=0, help="variants per utterance (default: ~1000 total)")
ap.add_argument("--analyse-only", action="store_true", help="cut + plot, don't generate variants")
a = ap.parse_args()
ROOT = Path(a.root).expanduser()
REAL = ROOT / "real"
FS = 16000


def convert(src: Path) -> Path:
    out = REAL / "converted" / (src.stem + ".wav")
    out.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(["afconvert", "-f", "WAVE", "-d", f"LEI16@{FS}", "-c", "1", str(src), str(out)], check=True)
    return out


def segments(x: np.ndarray):
    """Energy-based utterance finder. Returns (start, end) sample indices."""
    hop = FS // 100  # 10 ms
    frames = len(x) // hop
    rms = np.array([np.sqrt(np.mean(x[i * hop:(i + 1) * hop] ** 2) + 1e-12) for i in range(frames)])
    db = 20 * np.log10(rms)
    db = np.convolve(db, np.ones(5) / 5, mode="same")  # 50 ms smoothing so quieter takes aren't cut to their peaks
    floor = np.percentile(db, 30)
    peak = np.percentile(db, 99)
    thr = floor + max(6.0, (peak - floor) * 0.3)
    active = db > thr
    segs, i = [], 0
    while i < frames:
        if active[i]:
            j = i
            while j < frames and (active[j] or (j + 30 < frames and active[j:j + 40].any())):  # bridge gaps < 400 ms
                j += 1
            segs.append((i, j))
            i = j
        else:
            i += 1
    out = []
    for s, e in segs:
        # End at the last clearly-voiced frame: microWakeWord right-aligns positives (then adds exactly
        # 0.2 s of silence), so trailing noise after "rock" would shift where the model learns to fire.
        strong = np.nonzero(db[s:e] > thr + 3)[0]
        if len(strong):
            e = s + strong[-1] + 1
        dur = (e - s) / 100
        if 0.3 <= dur <= 2.5:  # "hey rock" is roughly 0.5-1.2 s
            out.append((max(0, (s - 15) * hop), min(len(x), (e + 4) * hop)))  # 150 ms lead, 40 ms tail
    return out, db, thr


def plot(name, x, db, thr, segs):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    t = np.arange(len(x)) / FS
    fig, ax = plt.subplots(2, 1, figsize=(12, 4), sharex=True)
    ax[0].plot(t, x, lw=0.4)
    for s, e in segs:
        ax[0].axvspan(s / FS, e / FS, color="tab:green", alpha=0.25)
    ax[1].plot(np.arange(len(db)) / 100, db, lw=0.8)
    ax[1].axhline(thr, color="tab:red", lw=0.8)
    ax[0].set_title(f"{name}: {len(segs)} utterance(s) found (green)")
    ax[1].set_ylabel("dBFS")
    ax[1].set_xlabel("s")
    fig.tight_layout()
    path = REAL / f"{name}_segments.png"
    fig.savefig(path, dpi=110)
    return path


def resample(y, factor):
    """Speed change by resampling (changes duration and pitch together, like talking faster)."""
    from scipy.signal import resample as sresample
    return sresample(y, max(1, int(len(y) / factor)))


def main():
    rec = sorted(p for p in Path(a.recordings).expanduser().iterdir()
                 if p.suffix.lower() in (".m4a", ".wav", ".caf", ".mp3", ".aiff", ".aif"))
    if not rec:
        raise SystemExit(f"No recordings in {a.recordings}")
    utt_dir = REAL / "utterances"
    if utt_dir.exists():
        shutil.rmtree(utt_dir)
    utt_dir.mkdir(parents=True)
    utts = []
    for r in rec:
        x, sr = sf.read(str(convert(r)), dtype="float32")
        segs, db, thr = segments(x)
        png = plot(r.stem, x, db, thr, segs)
        print(f"{r.name}: {len(x) / FS:.1f} s, {len(segs)} utterance(s): "
              + ", ".join(f"{(e - s) / FS:.2f}s@{s / FS:.1f}" for s, e in segs) + f"  -> {png}")
        for k, (s, e) in enumerate(segs):
            p = utt_dir / f"{r.stem}_{k + 1}.wav"
            sf.write(str(p), x[s:e], FS, subtype="PCM_16")
            utts.append(x[s:e])
    print(f"Total: {len(utts)} utterances in {utt_dir}")
    if a.analyse_only or not utts:
        return

    import librosa
    per = a.per_utterance or max(50, 1000 // len(utts))
    out = ROOT / "generated_samples"
    if out.exists():
        shutil.rmtree(out)
    out.mkdir()
    rng = random.Random(42)
    n = 0
    for u in utts:
        for _ in range(per):
            y = u.copy()
            y = resample(y, rng.uniform(0.85, 1.15))
            semis = rng.uniform(-2, 2)
            if abs(semis) > 0.2:
                y = librosa.effects.pitch_shift(y, sr=FS, n_steps=semis)
            y = y * (10 ** (rng.uniform(-12, 6) / 20))
            y = np.concatenate([np.zeros(int(FS * rng.uniform(0, 0.25)), dtype=np.float32), y.astype(np.float32)])
            peak = np.max(np.abs(y))
            if peak > 0.99:
                y = y * (0.99 / peak)
            sf.write(str(out / f"real_{n:05d}.wav"), y, FS, subtype="PCM_16")
            n += 1
    print(f"Wrote {n} augmented real-voice positives to {out}")


main()
