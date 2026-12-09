"""Receives recordings from the stick, transcribes them with audio.cpp, cleans them up and returns the text.

Run server/start.sh, which also starts audio.cpp and llama-server.
"""
import hmac
import io
import json
import re
import shutil
import subprocess
import time
import urllib.request
import uuid
import wave
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

import ogg_opus
from cleanup import clean_up

ROOT = Path(__file__).resolve().parent.parent
TOKEN = re.search(r'#define\s+STICK_TOKEN\s+"([^"]+)"', (ROOT / "include/secrets.h").read_text()).group(1)
ASR_URL = "http://127.0.0.1:8080/v1/audio/transcriptions"
NOTES = ROOT / "notes"
SAMPLE_RATE = 16000
MAX_BYTES = SAMPLE_RATE * 2 * 60  # /transcribe only: the old firmware's 60 s buffer
MAX_SEGMENT_BYTES = SAMPLE_RATE * 2 * 10  # /stream with raw PCM: the stick sends at most 4 s per request
MAX_OPUS_SEGMENT_BYTES = 64 * 1024  # with Opus (codec=opus): length-prefixed packets, about 3 KB per second of audio
# Streamed recordings arrive here a segment at a time, one folder per recording, until the last segment.
STREAMS = ROOT / "recordings" / "streams"
STREAM_ID = re.compile(r"[0-9a-f]{8,32}")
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
        subprocess.run(cmd, input=pcm, check=True, timeout=600)  # long notes too
        return opus
    except (OSError, subprocess.SubprocessError) as e:
        print(f"Opus encoding failed ({e}), saving WAV")
        wav = stem.with_suffix(".wav")
        wav.write_bytes(to_wav(pcm))
        return wav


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


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"  # 1.0 has no chunked replies

    def reply(self, status: int, text: str, keep_alive=False):
        data = text.encode()
        self.send_response(status)
        self.send_header("Content-Type", "text/plain; charset=utf-8")
        self.send_header("Content-Length", str(len(data)))
        if not keep_alive:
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

    def log_request(self, code="-", size="-"):
        if not self.path.startswith("/stream") or code != 200:  # one line per second of audio is noise
            super().log_request(code, size)

    def do_POST(self):
        url = urlparse(self.path)
        query = {k: v[0] for k, v in parse_qs(url.query).items()}
        mode = query.get("mode", "")
        if url.path not in ("/transcribe", "/stream") or mode not in ("keyboard", "note"):
            return self.reply(404, "not found")
        if not hmac.compare_digest(self.headers.get("Authorization", ""), f"Bearer {TOKEN}"):
            return self.reply(401, "unauthorized")
        size = int(self.headers.get("Content-Length") or 0)
        if url.path == "/stream":
            return self.stream_segment(query, size)
        if not 0 < size <= MAX_BYTES or size % 2:
            return self.reply(400, "bad length")
        start = time.monotonic()
        pcm = self.rfile.read(size)
        self.process(mode, pcm, time.monotonic() - start)

    def stream_segment(self, query: dict, size: int):
        """One piece of a recording that the stick sends while it records. Each is saved to disk before the
        reply, so a lost connection or a relay restart loses nothing the stick was told is safe. The last
        piece (final=1) puts them together and gets the transcript as its reply."""
        rec_id, seq, final = query.get("id", ""), query.get("seq", ""), query.get("final") == "1"
        opus = query.get("codec") == "opus"  # else raw 16 kHz 16-bit PCM, as the first streaming firmware sends
        limit = MAX_OPUS_SEGMENT_BYTES if opus else MAX_SEGMENT_BYTES
        if not STREAM_ID.fullmatch(rec_id) or not seq.isdigit() or (size % 2 and not opus) or not 0 <= size <= limit:
            self.rfile.read(size)  # so the kept-alive connection stays usable
            return self.reply(400, "bad segment", keep_alive=not final)
        data = self.rfile.read(size)
        folder = STREAMS / rec_id
        folder.mkdir(parents=True, exist_ok=True)
        part = folder / f"{int(seq):06d}.{'opus' if opus else 'pcm'}"
        if not part.exists():  # a repeat: the stick didn't get our reply last time, and sends it again
            tmp = part.with_suffix(".tmp")
            tmp.write_bytes(data)
            tmp.rename(part)  # whole or not at all
        if not final:
            return self.reply(200, "ok", keep_alive=True)

        parts = sorted(folder.glob("*.opus" if opus else "*.pcm"))
        missing = sorted(set(range(int(seq) + 1)) - {int(p.stem) for p in parts})
        if missing:  # the stick only moves on after an ok, so this means a part was lost on this side
            self.log_error("recording %s is missing segments %s", rec_id, missing)
        pcm = b"".join(p.read_bytes() for p in parts)
        if opus:  # kept for decoding on a failure, so the audio can be recovered
            try:
                pcm = ogg_opus.to_pcm(pcm)
            except Exception as e:
                self.log_error("decoding %s failed: %s", rec_id, e)
                self.reply(502, "decoding failed")
                return
        self.log_message("stream %s: %d segments, %.1fs of audio%s", rec_id, len(parts), len(pcm) / 2 / SAMPLE_RATE,
                         " (Opus)" if opus else "")
        if self.process(query["mode"], pcm, 0.0):
            shutil.rmtree(folder)  # kept when transcription failed, so the audio can be recovered

    def process(self, mode: str, pcm: bytes, upload_seconds: float) -> bool:
        """Transcribes a whole recording and replies: typed sentences in Keyboard mode, a note in Note mode."""
        if not pcm:
            self.reply(200, "")
            return True
        uploaded = time.monotonic()
        if mode == "note":  # keep the audio before transcribing, so a failed transcription loses nothing
            (NOTES / "audio").mkdir(parents=True, exist_ok=True)
            audio = save_note_audio(pcm, NOTES / "audio" / time.strftime("%Y%m%d-%H%M%S"))
        try:
            text = transcribe(to_wav(pcm))  # the original, not the denoised audio: denoising can hurt recognition
        except Exception as e:
            self.log_error("transcription failed: %s", e)
            self.reply(502, "transcription failed")
            return mode == "note"  # a note's audio is already saved

        self.log_message("%s: %.1fs of audio, upload %.1fs, transcription %.1fs, raw: %r",
                         mode, len(pcm) / 2 / SAMPLE_RATE, upload_seconds, time.monotonic() - uploaded, text)

        if mode == "note":
            self.reply(200, text)  # the audio is safe, so the stick needn't wait for the cleanup
            cleaned = " ".join(clean_up_long(text))
            with open(NOTES / f"{time.strftime('%Y-%m-%d')}.md", "a") as f:
                f.write(f"- {time.strftime('%H:%M')} {cleaned or '(nothing heard)'} ([audio](audio/{audio.name}))\n")
                if cleaned != text:
                    f.write(f"  - Raw: {text}\n")
        else:
            self.reply_stream(clean_up_long(text))
        return True


print("Relay listening on :8787")
ThreadingHTTPServer(("0.0.0.0", 8787), Handler).serve_forever()
