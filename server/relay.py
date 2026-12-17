"""Receives recordings from the stick, transcribes them with audio.cpp, cleans them up and returns the text.

Run server/start.sh, which also starts audio.cpp and llama-server.
"""
import hmac
import re
import shutil
import subprocess
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

import notes_db
import ogg_opus
from speech import SAMPLE_RATE, clean_up_long, to_wav, transcribe

ROOT = Path(__file__).resolve().parent.parent
TOKEN = re.search(r'#define\s+STICK_TOKEN\s+"([^"]+)"', (ROOT / "include/secrets.h").read_text()).group(1)
NOTES = ROOT / "notes"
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


def save_note_audio(pcm: bytes, stem: Path, original_ogg: bytes = None):
    """Saves two copies, both 24 kbps Opus (~10x smaller than WAV):
    - <stem>.opus, denoised, for listening. Falls back to a WAV, so the audio is never lost.
    - <stem>.raw.opus, as the speech recogniser heard it, which the dashboard uses to transcribe again or per
      speaker (denoising hurts the Dutch recognition). With the Opus stream these are the stick's own packets.
    Returns the two paths; the second is None if it couldn't be saved."""
    raw = stem.with_name(stem.name + ".raw.opus")
    encode = ["ffmpeg", "-v", "error", "-y", "-f", "s16le", "-ar", str(SAMPLE_RATE), "-ac", "1", "-i", "-"]
    try:
        if original_ogg:
            raw.write_bytes(original_ogg)
        else:
            subprocess.run(encode + ["-c:a", "libopus", "-b:a", "24k", str(raw)], input=pcm, check=True, timeout=600)
    except (OSError, subprocess.SubprocessError) as e:
        print(f"Saving the original audio failed ({e})")
        raw = None
    opus = stem.with_suffix(".opus")
    try:
        subprocess.run(encode + ["-af", DENOISE, "-c:a", "libopus", "-b:a", "24k", str(opus)],
                       input=pcm, check=True, timeout=600)  # long notes too
        return opus, raw
    except (OSError, subprocess.SubprocessError) as e:
        print(f"Opus encoding failed ({e}), saving WAV")
        wav = stem.with_suffix(".wav")
        wav.write_bytes(to_wav(pcm))
        return wav, raw


def db_write(what, *args, **kwargs):
    """A database problem must never cost a recording: the Markdown file and the audio are still written."""
    try:
        with DB_LOCK:  # the server answers each request on its own thread
            return what(DB, *args, **kwargs)
    except Exception as e:
        print(f"Notes database: {what.__name__} failed ({e})")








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
        original = None
        if opus:  # kept for decoding on a failure, so the audio can be recovered
            try:
                original = ogg_opus.wrap(ogg_opus.split_packets(pcm))
                pcm = ogg_opus.to_pcm(pcm)
            except Exception as e:
                self.log_error("decoding %s failed: %s", rec_id, e)
                self.reply(502, "decoding failed")
                return
        self.log_message("stream %s: %d segments, %.1fs of audio%s", rec_id, len(parts), len(pcm) / 2 / SAMPLE_RATE,
                         " (Opus)" if opus else "")
        if self.process(query["mode"], pcm, 0.0, original, "opus" if opus else "pcm"):
            shutil.rmtree(folder)  # kept when transcription failed, so the audio can be recovered

    def process(self, mode: str, pcm: bytes, upload_seconds: float, original_ogg: bytes = None, codec="pcm") -> bool:
        """Transcribes a whole recording and replies: typed sentences in Keyboard mode, a note in Note mode."""
        if not pcm:
            self.reply(200, "")
            return True
        uploaded = time.monotonic()
        seconds = len(pcm) / 2 / SAMPLE_RATE
        if mode == "note":  # keep the audio before transcribing, so a failed transcription loses nothing
            (NOTES / "audio").mkdir(parents=True, exist_ok=True)
            stamp = time.localtime()
            audio, raw_audio = save_note_audio(pcm, NOTES / "audio" / time.strftime("%Y%m%d-%H%M%S", stamp), original_ogg)
            note_id = db_write(notes_db.add_note, created_at=time.strftime("%Y-%m-%dT%H:%M:%S", stamp), audio=audio.name, audio_raw=raw_audio and raw_audio.name,
                               duration=round(seconds, 2), status="transcribing",
                               stats={"codec": codec, "upload_s": round(upload_seconds, 2)})
        try:
            text = transcribe(to_wav(pcm))  # the original, not the denoised audio: denoising can hurt recognition
        except Exception as e:
            self.log_error("transcription failed: %s", e)
            self.reply(502, "transcription failed")
            if mode == "note" and note_id:
                db_write(notes_db.update_note, note_id, status="failed", error=f"Transcription failed: {e}")
            return mode == "note"  # a note's audio is already saved
        transcribed = time.monotonic() - uploaded

        self.log_message("%s: %.1fs of audio, upload %.1fs, transcription %.1fs, raw: %r",
                         mode, seconds, upload_seconds, transcribed, text)

        if mode == "note":
            self.reply(200, text)  # the audio is safe, so the stick needn't wait for the cleanup
            if note_id:
                db_write(notes_db.update_note, note_id, raw_transcript=text, status="cleaning")
                db_write(notes_db.merge_stats, note_id, transcribe_s=round(transcribed, 2))
            started = time.monotonic()
            cleaned = " ".join(clean_up_long(text))
            if note_id:
                db_write(notes_db.update_note, note_id, transcript=cleaned, status="ready")
                db_write(notes_db.merge_stats, note_id, cleanup_s=round(time.monotonic() - started, 2))
            with open(NOTES / f"{time.strftime('%Y-%m-%d')}.md", "a") as f:
                f.write(f"- {time.strftime('%H:%M')} {cleaned or '(nothing heard)'} ([audio](audio/{audio.name}))\n")
                if cleaned != text:
                    f.write(f"  - Raw: {text}\n")
        else:
            self.reply_stream(clean_up_long(text))
        return True


DB = notes_db.connect(NOTES / "notes.db")
DB_LOCK = threading.Lock()
print("Relay listening on :8787")
ThreadingHTTPServer(("0.0.0.0", 8787), Handler).serve_forever()
