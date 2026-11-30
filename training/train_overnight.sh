#!/usr/bin/env bash
# Train the "Hey Rock" microWakeWord model overnight, then package it into the lab firmware.
#   watcher-lab/training/download.sh        (once; fetches ~8.5 GB)
#   watcher-lab/training/train_overnight.sh  (hours of CPU; resumable step by step)
#
# Recipe: OHF-Voice/micro-wake-word's basic_training_notebook (Nov 2026), with positives taken only
# from your own recordings (augmented). Negatives: the real recorded speech/noise feature sets.
# The macOS-voice corpus in watcher-lab/corpus is only a test set (labctl.py wake-eval --word mww_hey_rock).
# Licence: the precomputed negative features are CC-BY-NC-4.0 -> the model is non-commercial.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
LAB="$(dirname "$HERE")"
T="${WATCHER_TRAINING_DIR:-$HOME/esp/watcher-lab-training}"
cd "$T"
log() { echo "[$(date '+%H:%M:%S')] $*"; }
done_mark() { touch ".done_$1"; }
is_done() { [[ -f ".done_$1" ]]; }
REC="$HERE/recordings"
MWW=(env PYTHONPATH= venv-mww/bin/python)

# Keep the Mac awake for the whole run (released when this script exits).
caffeinate -i -w $$ &

# 1. Positives come ONLY from your own recordings (watcher-lab/training/recordings/), augmented.
#    No synthetic (TTS) voices are used for training, by request.
if ! is_done real_positives; then
  log "Preparing real-voice positives from $REC"
  "${MWW[@]}" "$HERE/prepare_real.py" --recordings "$REC" --root "$T"
  done_mark real_positives
fi

# 2. Near-miss NEGATIVES ("Hey Grok", "Hey Rob", "I like rock music", ...) from Piper's voices.
#    Synthetic voices are used only for things the model must IGNORE (approved 2026-11-16).
if ! is_done nearmiss; then
  log "Generating near-miss negatives (Piper voices, negatives only)"
  env PYTHONPATH="$T/piper-sample-generator" venv-psg/bin/python "$HERE/make_nearmiss.py" --root "$T"
  done_mark nearmiss
fi

# 2b. Your own near-miss phrases (recordings/nearmiss/: anything that is NOT "hey rock"), as negatives.
#     Re-run after adding recordings: rm .done_own_nearmiss .done_features .done_train; rm -rf nearmiss_own_features
if ! is_done own_nearmiss && compgen -G "$REC/nearmiss/*.*" >/dev/null; then
  log "Preparing your own near-miss negatives from $REC/nearmiss"
  "${MWW[@]}" "$HERE/prepare_own_nearmiss.py" --recordings "$REC/nearmiss" --root "$T" ${NEARMISS_HOLDOUT:+--holdout-range $NEARMISS_HOLDOUT}
  done_mark own_nearmiss
fi

# 0. Smoke run: a tiny end-to-end pass (60 positives, 200 steps) before the real thing.
if ! is_done smoke_train; then
  log "Smoke run (tiny end-to-end pass)"
  rm -rf smoke/generated_samples && mkdir -p smoke/generated_samples
  pos=(generated_samples/*.wav)
  cp "${pos[@]:0:60}" smoke/generated_samples/
  "${MWW[@]}" "$HERE/train_steps.py" --root "$T" --lab "$LAB" --smoke
fi

# 3-6. Unpack + resample augmentation audio, build features, train, export.
"${MWW[@]}" "$HERE/train_steps.py" --root "$T" --lab "$LAB"
log "Done. Rebuild the firmware (tools/lab.sh build hw / qemu), then score the held-out corpus:"
log "  tools/.venv/bin/python tools/labctl.py --to qemu wake-eval --word mww_hey_rock"
