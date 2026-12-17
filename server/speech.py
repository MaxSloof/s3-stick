"""Speech to text, shared by the relay (live recordings) and the dashboard (re-transcribing, speaker turns)."""
import io
import json
import os
import re
import subprocess
import urllib.request
import uuid
import wave

from cleanup import clean_up

ASR_URL = os.environ.get("ASR_URL", "http://127.0.0.1:8080/v1/audio/transcriptions")
SAMPLE_RATE = 16000


def to_wav(pcm: bytes) -> bytes:
    buf = io.BytesIO()
    with wave.open(buf, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(SAMPLE_RATE)
        w.writeframes(pcm)
    return buf.getvalue()


def transcribe(wav: bytes) -> str:
    b = uuid.uuid4().hex
    body = (
        f'--{b}\r\nContent-Disposition: form-data; name="model"\r\n\r\nparakeet\r\n'
        f'--{b}\r\nContent-Disposition: form-data; name="file"; filename="rec.wav"\r\n'
        "Content-Type: audio/wav\r\n\r\n"
    ).encode() + wav + f"\r\n--{b}--\r\n".encode()
    req = urllib.request.Request(ASR_URL, body, {"Content-Type": f"multipart/form-data; boundary={b}"})
    with urllib.request.urlopen(req, timeout=600) as r:  # long notes too
        return json.load(r)["text"].strip()


def clean_up_long(text: str, max_words=1000):
    """clean_up() in pieces of whole sentences. The LLM's 8192-token context has to hold the transcript and
    its cleaned copy, which a long note (more than ~15 minutes of speech) would overflow."""
    piece = []
    for sentence in re.split(r"(?<=[.!?])\s+", text):
        if piece and len(" ".join(piece + [sentence]).split()) > max_words:
            yield from clean_up(" ".join(piece))
            piece = []
        piece.append(sentence)
    if piece:
        yield from clean_up(" ".join(piece))


def decode(path) -> bytes:
    """Any audio file to 16 kHz mono 16-bit PCM, with ffmpeg."""
    cmd = ["ffmpeg", "-v", "error", "-i", str(path), "-f", "s16le", "-ar", str(SAMPLE_RATE), "-ac", "1", "-"]
    return subprocess.run(cmd, check=True, stdout=subprocess.PIPE, timeout=600).stdout
