"""Speaker separation ("diarization"): who spoke when.

Two small neural networks run on the CPU through sherpa-onnx, about 34 MB of models in all:
1. A segmentation model (pyannote 3.0) slides a 10 s window over the audio and marks, every ~17 ms, which of up
   to three local voices is talking. That gives stretches of speech that each belong to one voice.
2. An embedding model (WeSpeaker ResNet34) turns each stretch into a "voiceprint": 256 numbers that are close
   together for the same voice and far apart for different ones, whatever the language.
Clustering then groups stretches whose voiceprints are close. Without a known number of speakers, two groups merge
while their distance is below THRESHOLD; 0.6 to 0.9 told 4 speakers and 1 speaker apart correctly in a test.

The models only say *when* each speaker talks, not what they said. The dashboard therefore cuts the recording into
turns and sends each one to the speech recogniser separately (see dashboard.py).
"""
import os
from pathlib import Path

MODELS = Path(os.environ.get("SPEAKER_MODELS", Path.home() / "models" / "speaker-diarization"))
SEGMENTATION = MODELS / "sherpa-onnx-pyannote-segmentation-3-0" / "model.onnx"
EMBEDDING = MODELS / "wespeaker_en_voxceleb_resnet34_LM.onnx"
THRESHOLD = float(os.environ.get("SPEAKER_THRESHOLD", "0.7"))
SAMPLE_RATE = 16000

_diarizers = {}


def unavailable() -> str:
    """Why speaker separation can't run, or '' if it can."""
    try:
        import numpy  # noqa: F401
        import sherpa_onnx  # noqa: F401
    except ImportError:
        return "the sherpa-onnx and numpy Python packages are not installed"
    for f in (SEGMENTATION, EMBEDDING):
        if not f.exists():
            return f"{f} is missing: run server/get_speaker_models.sh"
    return ""


def _diarizer(num_speakers: int):
    """Loading the models takes a moment, so each configuration is kept."""
    if num_speakers not in _diarizers:
        import sherpa_onnx as so
        threads = min(4, os.cpu_count() or 1)
        config = so.OfflineSpeakerDiarizationConfig(
            segmentation=so.OfflineSpeakerSegmentationModelConfig(
                pyannote=so.OfflineSpeakerSegmentationPyannoteModelConfig(model=str(SEGMENTATION)), num_threads=threads),
            embedding=so.SpeakerEmbeddingExtractorConfig(model=str(EMBEDDING), num_threads=threads),
            clustering=so.FastClusteringConfig(num_clusters=num_speakers or -1, threshold=THRESHOLD),
            min_duration_on=0.3,  # ignore speech shorter than this
            min_duration_off=0.5,  # and pauses shorter than this
        )
        if not config.validate():
            raise RuntimeError("invalid speaker model configuration")
        _diarizers[num_speakers] = so.OfflineSpeakerDiarization(config)
    return _diarizers[num_speakers]


def segments(pcm: bytes, num_speakers: int = 0):
    """16 kHz 16-bit mono PCM to [(start_s, end_s, speaker_index)]. num_speakers 0 means: find out."""
    import numpy as np
    samples = np.frombuffer(pcm, dtype=np.int16).astype(np.float32) / 32768
    result = _diarizer(num_speakers).process(samples).sort_by_start_time()
    return [(s.start, s.end, s.speaker) for s in result]


def turns(segs, duration: float, min_turn=0.8):
    """Speaker segments to turns: what one speaker says before someone else talks.

    - Neighbouring segments of the same speaker become one turn.
    - A turn shorter than min_turn (a cough, "mm-hm" or a misheard bit), or one said entirely over the turn before
      it, goes to that turn. Its words are then transcribed as part of that turn.
    - Speakers are numbered 1, 2, ... in the order they first speak.
    - Each turn gets cut points (cut_start, cut_end) halfway into the pauses around it, from 0 to the end, so the
      cuts cover the whole recording and no word falls between two turns when they are transcribed.
    """
    out = []
    for start, end, spk in sorted(segs):
        # The same speaker, too short to count, or said entirely over the previous turn (an interjection).
        if out and (out[-1]["spk"] == spk or end - start < min_turn or end <= out[-1]["end"]):
            out[-1]["end"] = max(out[-1]["end"], end)
        else:
            out.append({"start": start, "end": end, "spk": spk})
    merged = []  # a short first turn may still be followed by its own speaker
    for t in out:
        if merged and merged[-1]["spk"] == t["spk"]:
            merged[-1]["end"] = max(merged[-1]["end"], t["end"])
        else:
            merged.append(t)
    numbers = {}
    for i, t in enumerate(merged):
        t["speaker"] = numbers.setdefault(t.pop("spk"), len(numbers) + 1)
        t["cut_start"] = 0.0 if i == 0 else (merged[i - 1]["end"] + t["start"]) / 2
        t["cut_end"] = duration if i == len(merged) - 1 else (t["end"] + merged[i + 1]["start"]) / 2
        t["cut_end"] = max(t["cut_end"], t["cut_start"])  # overlapping speech
        for k in ("start", "end", "cut_start", "cut_end"):
            t[k] = round(t[k], 2)
    return merged
