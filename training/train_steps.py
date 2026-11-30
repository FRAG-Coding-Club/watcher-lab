"""Steps 3-6 of the "Hey Rock" training (run by train_overnight.sh inside venv-mww).

Each step leaves a .done_<step> marker in the training directory, so an interrupted run resumes.
The feature/augmentation settings and training config reproduce OHF-Voice/micro-wake-word's
basic_training_notebook (Nov 2026); additions are marked ADDED.
"""
import argparse
import datetime as dt
import os
import shutil
import subprocess
import sys
import tarfile
import zipfile
from pathlib import Path

ap = argparse.ArgumentParser()
ap.add_argument("--root", required=True)
ap.add_argument("--lab", required=True)
ap.add_argument("--smoke", action="store_true", help="tiny end-to-end run in <root>/smoke (no packaging)")
ap.add_argument("--only-unpack", action="store_true", help="just unpack/resample the augmentation audio")
a = ap.parse_args()
ROOT, LAB = Path(a.root), Path(a.lab)
SMOKE = a.smoke
os.chdir(ROOT)


def log(msg):
    print(f"[{dt.datetime.now():%H:%M:%S}] {msg}", flush=True)


def done(step):
    return (ROOT / f".done_{step}").exists()


def mark(step):
    (ROOT / f".done_{step}").touch()


# ---------------------------------------------------------------- 3. unpack + resample
def to_16k_wavs(files, out_dir):
    import numpy as np
    import soundfile as sf
    from scipy.io import wavfile
    from scipy.signal import resample_poly

    out_dir.mkdir(exist_ok=True)
    ok = bad = 0
    for f in files:
        dst = out_dir / (f.stem + ".wav")
        if dst.exists():
            continue
        try:
            data, sr = sf.read(str(f), always_2d=True)
            mono = data.mean(axis=1)
            if sr != 16000:
                g = np.gcd(int(sr), 16000)
                mono = resample_poly(mono, 16000 // g, int(sr) // g)
            wavfile.write(dst, 16000, (np.clip(mono, -1, 1) * 32767).astype(np.int16))
            ok += 1
        except Exception:  # noqa: BLE001 - a few clips in these sets are unreadable
            bad += 1
    log(f"  {out_dir.name}: {ok} converted, {bad} skipped")


if not done("unpack"):
    log("Unpacking augmentation audio and negative features")
    if not Path("audioset/audio").exists():
        Path("audioset").mkdir(exist_ok=True)
        with tarfile.open("downloads/audioset_bal_train09.tar") as t:
            t.extractall("audioset")
    to_16k_wavs(sorted(Path("audioset").glob("**/*.flac")), Path("audioset_16k"))
    if not Path("fma/fma_small").exists():
        with zipfile.ZipFile("downloads/fma_xs.zip") as z:
            z.extractall("fma")
    to_16k_wavs(sorted(Path("fma").glob("**/*.mp3")), Path("fma_16k"))
    Path("negative_datasets").mkdir(exist_ok=True)
    for name in ["dinner_party", "dinner_party_eval", "no_speech", "speech"]:
        if not Path(f"negative_datasets/{name}").exists():
            with zipfile.ZipFile(f"downloads/{name}.zip") as z:
                z.extractall("negative_datasets")
    mark("unpack")
if a.only_unpack:
    log("Unpack done.")
    sys.exit(0)

# ---------------------------------------------------------------- 4. features
from microwakeword.audio.augmentation import Augmentation  # noqa: E402
from microwakeword.audio.clips import Clips  # noqa: E402
from microwakeword.audio.spectrograms import SpectrogramGeneration  # noqa: E402
from mmap_ninja.ragged import RaggedMmap  # noqa: E402


def augmenter():
    return Augmentation(
        augmentation_duration_s=3.2,
        augmentation_probabilities={
            "SevenBandParametricEQ": 0.1, "TanhDistortion": 0.1, "PitchShift": 0.1, "BandStopFilter": 0.1,
            "AddColorNoise": 0.1, "AddBackgroundNoise": 0.75, "Gain": 1.0, "RIR": 0.5,
        },
        impulse_paths=["mit_rirs"],
        background_paths=["fma_16k", "audioset_16k"],
        background_min_snr_db=-5,
        background_max_snr_db=10,
        min_jitter_s=0.195,
        max_jitter_s=0.205,
    )


def build_features(input_dir, pattern, out_root):
    clips = Clips(input_directory=input_dir, file_pattern=pattern, max_clip_duration_s=None,
                  remove_silence=False, random_split_seed=10, split_count=0.1)
    aug = augmenter()
    for split, name, rep, slide in [("training", "train", 2, 10), ("validation", "validation", 1, 10),
                                    ("testing", "test", 1, 1)]:
        out = Path(out_root) / split
        out.mkdir(parents=True, exist_ok=True)
        if (out / "wakeword_mmap").exists():
            continue
        spec = SpectrogramGeneration(clips=clips, augmenter=aug, slide_frames=slide, step_ms=10)
        RaggedMmap.from_generator(out_dir=str(out / "wakeword_mmap"),
                                  sample_generator=spec.spectrogram_generator(split=name, repeat=rep),
                                  batch_size=100, verbose=True)


POS_DIR, NEAR_DIR = ("smoke/generated_samples", "smoke/nearmiss_samples") if SMOKE else ("generated_samples", "nearmiss_samples")
POS_FEAT, NEAR_FEAT = ("smoke/generated_augmented_features", "smoke/nearmiss_features") if SMOKE else \
    ("generated_augmented_features", "nearmiss_features")
STEP = (lambda x: f"smoke_{x}") if SMOKE else (lambda x: x)
# ADDED: your own near-miss phrases (prepare_own_nearmiss.py). Same voice as the positives, so they force the
# model to learn the word itself rather than "this voice -> fire".
OWN_DIR, OWN_FEAT = "nearmiss_own_samples", "nearmiss_own_features"

if not done(STEP("features")):
    log("Building positive features")
    build_features(POS_DIR, "*.wav", POS_FEAT)
    if Path(NEAR_DIR).exists() and any(Path(NEAR_DIR).glob("**/*.wav")):
        log("Building near-miss negative features")  # ADDED
        build_features(NEAR_DIR, "**/*.wav", NEAR_FEAT)
    if not SMOKE and Path(OWN_DIR).exists() and any(Path(OWN_DIR).glob("*.wav")):
        log("Building your own near-miss negative features")  # ADDED
        build_features(OWN_DIR, "*.wav", OWN_FEAT)
    mark(STEP("features"))

# ---------------------------------------------------------------- 5. train
if not done(STEP("train")):
    import yaml

    neg = lambda d, w, trunc="random": {"features_dir": d, "sampling_weight": w, "penalty_weight": 1.0,  # noqa: E731
                                         "truth": False, "truncation_strategy": trunc, "type": "mmap"}
    config = {
        "window_step_ms": 10,
        "train_dir": "smoke/trained_models/hey_rock" if SMOKE else "trained_models/hey_rock",
        "features": [
            {"features_dir": POS_FEAT, "sampling_weight": 2.0, "penalty_weight": 1.0,
             "truth": True, "truncation_strategy": "truncate_start", "type": "mmap"},
            neg("negative_datasets/speech", 10.0),
            neg("negative_datasets/dinner_party", 10.0),
            neg("negative_datasets/no_speech", 5.0),
            neg("negative_datasets/dinner_party_eval", 0.0, "split"),
        ] + ([neg(NEAR_FEAT, 3.0, "truncate_start")] if Path(NEAR_FEAT).exists() else [])  # ADDED
          + ([neg(OWN_FEAT, 5.0, "truncate_start")] if not SMOKE and Path(OWN_FEAT).exists() else []),  # ADDED
        "training_steps": [200 if SMOKE else 10000],
        "positive_class_weight": [1],
        "negative_class_weight": [20],
        "learning_rates": [0.001],
        "batch_size": 128,
        "time_mask_max_size": [0], "time_mask_count": [0], "freq_mask_max_size": [0], "freq_mask_count": [0],
        "eval_step_interval": 100 if SMOKE else 500,
        "clip_duration_ms": 1500,
        "target_minimization": 0.9,
        "minimization_metric": None,
        "maximization_metric": "average_viable_recall",
    }
    cfg_path = "smoke/training_parameters.yaml" if SMOKE else "training_parameters.yaml"
    Path(cfg_path).parent.mkdir(exist_ok=True)
    Path(cfg_path).write_text(yaml.dump(config))
    log("Training (10k steps; hours on CPU)")
    subprocess.run([sys.executable, "-m", "microwakeword.model_train_eval",
                    f"--training_config={cfg_path}", "--train", "1", "--restore_checkpoint", "1",
                    "--test_tf_nonstreaming", "0", "--test_tflite_nonstreaming", "0",
                    "--test_tflite_nonstreaming_quantized", "0", "--test_tflite_streaming", "0",
                    "--test_tflite_streaming_quantized", "1", "--use_weights", "best_weights",
                    "mixednet", "--pointwise_filters", "64,64,64,64", "--repeat_in_block", "1, 1, 1, 1",
                    "--mixconv_kernel_sizes", "[5], [7,11], [9,15], [23]", "--residual_connection", "0,0,0,0",
                    "--first_conv_filters", "32", "--first_conv_kernel_size", "5", "--stride", "3"],
                   check=True)
    mark(STEP("train"))

if SMOKE:
    out = Path("smoke/trained_models/hey_rock/tflite_stream_state_internal_quant/stream_state_internal_quant.tflite")
    log(f"SMOKE OK: produced {out} ({out.stat().st_size} B). Pipeline works end to end.")
    sys.exit(0)

# ---------------------------------------------------------------- 6. package into the firmware
tfl = Path("trained_models/hey_rock/tflite_stream_state_internal_quant/stream_state_internal_quant.tflite")
models = LAB / "firmware" / "models"
shutil.copy(tfl, models / "hey_rock.tflite")
# Starting point for the decision threshold; tune it from the held-out corpus scores.
# 0.80: v3 (2026-11-17) scored one of your own takes at exactly 0.90, while your held-out near-misses peak at 0.37.
cutoff, window, arena = 0.80, 5, 30000
(models / "hey_rock.json").write_text(
    '{\n  "type": "micro", "wake_word": "Hey Rock", "model": "hey_rock.tflite", "version": 2,\n'
    f'  "micro": {{"probability_cutoff": {cutoff}, "feature_step_size": 10, "sliding_window_size": {window},'
    f' "tensor_arena_size": {arena}}}\n}}\n')
(LAB / "firmware" / "main" / "hey_rock_model.h").write_text(f"""// Generated by training/train_steps.py on {dt.datetime.now():%Y-%m-%d %H:%M}. Edit the cutoff after scoring
// the held-out corpus (labctl.py wake-eval --word mww_hey_rock).
#pragma once
extern const uint8_t hey_rock_start[] asm("_binary_hey_rock_tflite_start");
extern const uint8_t hey_rock_end[] asm("_binary_hey_rock_tflite_end");
#define HEY_ROCK_MODEL mww_model_t{{"mww_hey_rock", "Hey Rock", hey_rock_start, (size_t)(hey_rock_end - hey_rock_start), {cutoff}f, {window}, {arena}}}
""")
# CMake decides whether to embed hey_rock.tflite at configure time, and mww.cc picks up the header via
# __has_include: touch both so the next `lab.sh build` reconfigures and recompiles.
for f in (LAB / "firmware" / "main" / "CMakeLists.txt", LAB / "firmware" / "main" / "mww.cc"):
    f.touch()
log(f"Packaged {tfl.stat().st_size} B model into {models}/hey_rock.tflite")
