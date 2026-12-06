"""Receives recordings from the stick, transcribes them with audio.cpp, cleans them up and returns the text.

Start audio.cpp first; it keeps the model loaded (a cold CLI run takes ~10 s):
  audiocpp_server --backend metal --task asr --family parakeet_tdt --model-id parakeet \
    --model ~/models/Parakeet-TDT-0.6B-v3-GGUF/parakeet-tdt-0.6b-v3-q8_0.gguf
Then llama-server for the cleanup (without it you get the raw transcript):
  llama-server --host 127.0.0.1 --port 8081 -np 1 -c 8192 -m ~/models/gemma-3-4b-it-GGUF/gemma-3-4b-it-Q4_K_M.gguf
Then: python3 server/relay.py
"""
import hmac
import io
import json
import re
import subprocess
import time
import urllib.request
import uuid
import wave
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

from cleanup import clean_up

ROOT = Path(__file__).resolve().parent.parent
TOKEN = re.search(r'#define\s+STICK_TOKEN\s+"([^"]+)"', (ROOT / "include/secrets.h").read_text()).group(1)
ASR_URL = "http://127.0.0.1:8080/v1/audio/transcriptions"
NOTES = ROOT / "notes"
SAMPLE_RATE = 16000
MAX_BYTES = SAMPLE_RATE * 2 * 60  # matches the stick's 60 s buffer
# Tuned on the stick's mic, which picks up an electrical whine at ~5.8 kHz (and 2.9 kHz) on top of hiss.
# Low-pass at 4.5 kHz removes the whine (speech stays clear: phones cut at 3.4 kHz), the notch the 2.9 kHz
# tone, then afftdn the remaining hiss. Background went from -27 to -72 dBFS, speech level unchanged.
DENOISE = "lowpass=f=4500,lowpass=f=4500,bandreject=f=2880:width_type=h:w=150,afftdn=nr=40:nf=-20"


def save_note_audio(pcm: bytes, stem: Path) -> Path:
    """Denoised 24 kbps Opus (~10x smaller than WAV); falls back to the raw WAV so audio is never lost."""
    opus = stem.with_suffix(".opus")
    cmd = ["ffmpeg", "-v", "error", "-y", "-f", "s16le", "-ar", str(SAMPLE_RATE), "-ac", "1", "-i", "-",
           "-af", DENOISE, "-c:a", "libopus", "-b:a", "24k", str(opus)]
    try:
        subprocess.run(cmd, input=pcm, check=True, timeout=60)
        return opus
    except (OSError, subprocess.SubprocessError) as e:
        print(f"Opus encoding failed ({e}), saving WAV")
        wav = stem.with_suffix(".wav")
        wav.write_bytes(to_wav(pcm))
        return wav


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
    with urllib.request.urlopen(req, timeout=60) as r:
        return json.load(r)["text"].strip()


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"  # 1.0 has no chunked replies

    def reply(self, status: int, text: str):
        data = text.encode()
        self.send_response(status)
        self.send_header("Content-Type", "text/plain; charset=utf-8")
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(data)

    def reply_stream(self, sentences):
        """Sends each sentence when it is ready. Chunked, so the stick can tell a finished reply from a lost connection."""
        self.send_response(200)
        self.send_header("Content-Type", "text/plain; charset=utf-8")
        self.send_header("Transfer-Encoding", "chunked")
        self.send_header("Connection", "close")
        self.end_headers()
        for sentence in sentences:
            # The space keeps it apart from the next sentence or dictation, and tells the stick the last word is complete.
            data = (sentence + " ").encode()
            self.wfile.write(b"%x\r\n%s\r\n" % (len(data), data))
            self.log_message("typed: %r", sentence)
        self.wfile.write(b"0\r\n\r\n")

    def do_POST(self):
        url = urlparse(self.path)
        mode = parse_qs(url.query).get("mode", [""])[0]
        if url.path != "/transcribe" or mode not in ("keyboard", "note"):
            return self.reply(404, "not found")
        if not hmac.compare_digest(self.headers.get("Authorization", ""), f"Bearer {TOKEN}"):
            return self.reply(401, "unauthorized")
        size = int(self.headers.get("Content-Length") or 0)
        if not 0 < size <= MAX_BYTES or size % 2:
            return self.reply(400, "bad length")
        start = time.monotonic()
        pcm = self.rfile.read(size)
        uploaded = time.monotonic()

        if mode == "note":  # keep the audio before transcribing, so a failed transcription loses nothing
            (NOTES / "audio").mkdir(parents=True, exist_ok=True)
            audio = save_note_audio(pcm, NOTES / "audio" / time.strftime("%Y%m%d-%H%M%S"))
        try:
            text = transcribe(to_wav(pcm))  # the original, not the denoised audio: denoising can hurt recognition
        except Exception as e:
            self.log_error("transcription failed: %s", e)
            return self.reply(502, "transcription failed")

        self.log_message("%s: upload %.1fs, transcription %.1fs, raw: %r",
                         mode, uploaded - start, time.monotonic() - uploaded, text)

        if mode == "note":
            self.reply(200, text)  # the audio is safe, so the stick needn't wait for the cleanup
            cleaned = " ".join(clean_up(text))
            with open(NOTES / f"{time.strftime('%Y-%m-%d')}.md", "a") as f:
                f.write(f"- {time.strftime('%H:%M')} {cleaned or '(nothing heard)'} ([audio](audio/{audio.name}))\n")
                if cleaned != text:
                    f.write(f"  - Raw: {text}\n")
        else:
            self.reply_stream(clean_up(text))


print("Relay listening on :8787")
ThreadingHTTPServer(("0.0.0.0", 8787), Handler).serve_forever()
