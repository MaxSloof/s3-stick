#!/bin/bash
# Downloads the two speaker-separation models (about 34 MB) to ~/models/speaker-diarization, or $SPEAKER_MODELS.
# See diarize.py for what each one does.
set -euo pipefail
DIR=${SPEAKER_MODELS:-$HOME/models/speaker-diarization}
mkdir -p "$DIR"
cd "$DIR"
BASE=https://github.com/k2-fsa/sherpa-onnx/releases/download
if [ ! -f sherpa-onnx-pyannote-segmentation-3-0/model.onnx ]; then
  echo "Segmentation model (pyannote 3.0, 6 MB)"
  curl -fL# "$BASE/speaker-segmentation-models/sherpa-onnx-pyannote-segmentation-3-0.tar.bz2" | tar xj
fi
if [ ! -f wespeaker_en_voxceleb_resnet34_LM.onnx ]; then
  echo "Voiceprint model (WeSpeaker ResNet34, 26 MB)"
  # "recongition" is how the release is spelled upstream.
  curl -fL# -o wespeaker_en_voxceleb_resnet34_LM.onnx.part \
    "$BASE/speaker-recongition-models/wespeaker_en_voxceleb_resnet34_LM.onnx"
  mv wespeaker_en_voxceleb_resnet34_LM.onnx.part wespeaker_en_voxceleb_resnet34_LM.onnx
fi
echo "Models are in $DIR"
python3 -c "import sherpa_onnx, numpy" 2>/dev/null || echo "Now install the Python packages: pip3 install sherpa-onnx numpy"
