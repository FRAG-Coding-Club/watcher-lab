#!/usr/bin/env bash
# Fetch everything the "Hey Rock" microWakeWord training needs. Downloads only: no processing,
# no training (see train_overnight.sh). Resumable: re-run to continue after an interruption.
# ~8.5 GB into $T. NOTE: the negative feature sets are CC-BY-NC-4.0, so any model trained with
# them is for non-commercial use.
set -euo pipefail
T="${WATCHER_TRAINING_DIR:-$HOME/esp/watcher-lab-training}"
mkdir -p "$T/downloads" && cd "$T"
PY311="$(brew --prefix python@3.11)/bin/python3.11"
fetch() {  # url dest
  echo "== $2"
  curl -fL --retry 5 --retry-delay 5 -C - -o "$2" "$1"
}

# --- code
[[ -d micro-wake-word ]] || git clone -q https://github.com/OHF-Voice/micro-wake-word.git
[[ -d piper-sample-generator ]] || git clone -q -b mps-support https://github.com/kahrendt/piper-sample-generator.git

# --- Python environments (kept separate: piper's webrtcvad clashes with microWakeWord's)
if [[ ! -x venv-mww/bin/python ]]; then
  "$PY311" -m venv venv-mww
  venv-mww/bin/pip install -q --upgrade pip
  # datasets 4.x decodes audio via torchcodec (needs torch + FFmpeg); 3.x uses soundfile/librosa.
  venv-mww/bin/pip install -q -e ./micro-wake-word "datasets<4" librosa scipy soundfile tensorboard  # tensorboard: training logs via tf.summary
fi
if [[ ! -x venv-psg/bin/python ]]; then
  "$PY311" -m venv venv-psg
  venv-psg/bin/pip install -q --upgrade pip
  venv-psg/bin/pip install -q piper-sample-generator==3.2.0
fi

# --- Piper multi-speaker LibriTTS voice, ONNX (positives + near-miss negatives)
mkdir -p voices
for f in en_US-libritts_r-medium.onnx en_US-libritts_r-medium.onnx.json; do
  fetch "https://huggingface.co/rhasspy/piper-voices/resolve/main/en/en_US/libritts_r/medium/$f" "voices/$f"
done

# --- Augmentation audio
fetch https://huggingface.co/datasets/agkphysics/AudioSet/resolve/6762f044d1c88619c7f2006486036192128fb07e/data/bal_train09.tar \
      downloads/audioset_bal_train09.tar
fetch https://huggingface.co/datasets/mchl914/fma_xsmall/resolve/main/fma_xs.zip downloads/fma_xs.zip
# MIT room impulse responses: 270 small 16 kHz WAVs, fetched file by file (the `datasets`
# loader for this repo fails as of Nov 2026).
mkdir -p mit_rirs
curl -fsSL "https://huggingface.co/api/datasets/davidscripka/MIT_environmental_impulse_responses/tree/main/16khz" \
  | "$PY311" -c 'import sys, json; [print(x["path"]) for x in json.load(sys.stdin) if x["path"].endswith(".wav")]' \
  | while read -r f; do
      out="mit_rirs/$(basename "$f")"
      [[ -s "$out" ]] || curl -fsSL --retry 3 -o "$out" "https://huggingface.co/datasets/davidscripka/MIT_environmental_impulse_responses/resolve/main/$f"
    done
echo "MIT RIRs: $(ls mit_rirs | wc -l | tr -d ' ') files"

# --- Precomputed negative spectrogram features (CC-BY-NC-4.0)
for f in dinner_party.zip dinner_party_eval.zip no_speech.zip speech.zip; do
  fetch "https://huggingface.co/datasets/kahrendt/microwakeword/resolve/main/$f" "downloads/$f"
done
echo "All downloads complete in $T"
du -sh "$T"
