"""The notes database: one SQLite file, notes/notes.db, that the relay writes and the dashboard reads and edits.

SQLite needs no server: it is a file plus Python's built-in sqlite3 module. WAL mode lets the relay add a note
while the dashboard is reading, and busy_timeout makes a writer wait for the other instead of failing.
"""
import json
import re
import sqlite3
import subprocess
import time
from pathlib import Path

NOTES = Path(__file__).resolve().parent.parent / "notes"

SCHEMA = """
CREATE TABLE IF NOT EXISTS notes (
    id INTEGER PRIMARY KEY,
    created_at TEXT NOT NULL,              -- local time, 2026-12-17T18:30:05
    title TEXT NOT NULL DEFAULT '',        -- '' = not set; the dashboard then shows the first words
    category TEXT NOT NULL DEFAULT '',
    transcript TEXT NOT NULL DEFAULT '',   -- cleaned up by the LLM
    raw_transcript TEXT NOT NULL DEFAULT '',
    audio TEXT,                            -- file in notes/audio: denoised, for listening
    audio_raw TEXT,                        -- file in notes/audio: as the stick sent it, for speech recognition
    duration REAL,                         -- seconds
    status TEXT NOT NULL DEFAULT 'ready',  -- transcribing, cleaning, ready, failed
    error TEXT NOT NULL DEFAULT '',
    source TEXT NOT NULL DEFAULT 'stick',  -- stick, or import (from the Markdown files)
    stats TEXT NOT NULL DEFAULT '{}',      -- JSON: codec, upload_s, transcribe_s, cleanup_s
    segments TEXT,                         -- JSON list of speaker turns, NULL until speakers are separated
    speaker_names TEXT NOT NULL DEFAULT '{}',  -- JSON: {"1": "Max"}
    auto_done INTEGER NOT NULL DEFAULT 0,  -- 1 once the dashboard has queued its automatic jobs
    updated_at TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS notes_created ON notes(created_at);
CREATE TABLE IF NOT EXISTS jobs (
    id INTEGER PRIMARY KEY,
    note_id INTEGER NOT NULL REFERENCES notes(id) ON DELETE CASCADE,
    kind TEXT NOT NULL,                    -- transcribe, speakers, title
    args TEXT NOT NULL DEFAULT '{}',
    state TEXT NOT NULL DEFAULT 'queued',  -- queued, running, done, failed
    error TEXT NOT NULL DEFAULT '',
    created_at TEXT NOT NULL,
    finished_at TEXT
);
"""


def now() -> str:
    return time.strftime("%Y-%m-%dT%H:%M:%S")


def connect(path: Path = None) -> sqlite3.Connection:
    path = path or NOTES / "notes.db"
    path.parent.mkdir(parents=True, exist_ok=True)
    db = sqlite3.connect(path, timeout=10, isolation_level=None, check_same_thread=False)  # autocommit
    db.row_factory = sqlite3.Row
    db.execute("PRAGMA journal_mode=WAL")
    db.execute("PRAGMA foreign_keys=ON")
    db.executescript(SCHEMA)
    return db


def add_note(db, **fields) -> int:
    fields.setdefault("created_at", now())
    fields["updated_at"] = now()
    if isinstance(fields.get("stats"), dict):
        fields["stats"] = json.dumps(fields["stats"])
    cols = ", ".join(fields)
    marks = ", ".join("?" * len(fields))
    return db.execute(f"INSERT INTO notes ({cols}) VALUES ({marks})", list(fields.values())).lastrowid


def update_note(db, note_id: int, **fields):
    for k in ("stats", "segments", "speaker_names"):
        if k in fields and not isinstance(fields[k], (str, type(None))):
            fields[k] = json.dumps(fields[k])
    fields["updated_at"] = now()
    sets = ", ".join(f"{k} = ?" for k in fields)
    db.execute(f"UPDATE notes SET {sets} WHERE id = ?", [*fields.values(), note_id])


def merge_stats(db, note_id: int, **stats):
    row = db.execute("SELECT stats FROM notes WHERE id = ?", (note_id,)).fetchone()
    update_note(db, note_id, stats={**json.loads(row["stats"] or "{}"), **stats})


def duration_of(path: Path):
    """Length in seconds from ffprobe, or None."""
    try:
        out = subprocess.run(["ffprobe", "-v", "error", "-show_entries", "format=duration", "-of", "csv=p=0", str(path)],
                             capture_output=True, text=True, timeout=30).stdout
        return round(float(out), 2)
    except (OSError, ValueError, subprocess.SubprocessError):
        return None


# Lines that the relay writes to notes/YYYY-MM-DD.md:
#   - 18:30 The cleaned note. ([audio](audio/20261217-183005.opus))
#     - Raw: the transcript as heard
NOTE_LINE = re.compile(r"- (\d\d:\d\d) (.*?)(?: \(\[audio\]\(audio/([^)]+)\)\))?$")
RAW_LINE = re.compile(r"\s+- Raw: (.*)$")
AUDIO_STEM = re.compile(r"(\d{4})(\d\d)(\d\d)-(\d\d)(\d\d)(\d\d)")


def parse_markdown(day: str, text: str):
    """Yields dicts of the notes in one day's Markdown file."""
    note = None
    for line in text.splitlines():
        if m := NOTE_LINE.match(line):
            if note:
                yield note
            hhmm, body, audio = m.groups()
            created = f"{day}T{hhmm}:00"
            if audio and (s := AUDIO_STEM.match(audio)):  # the audio name has the seconds too
                created = "{}-{}-{}T{}:{}:{}".format(*s.groups())
            body = "" if body == "(nothing heard)" else body
            note = {"created_at": created, "transcript": body, "raw_transcript": body, "audio": audio}
        elif note and (m := RAW_LINE.match(line)):
            note["raw_transcript"] = m.group(1)
    if note:
        yield note


def import_history(db, notes_dir: Path = NOTES) -> int:
    """Adds notes from the Markdown files, and audio files that no note points to (a failed transcription), that
    aren't in the database yet. Safe to run at every start: a note is recognised by its audio file name."""
    known = {r[0] for r in db.execute("SELECT audio FROM notes WHERE audio IS NOT NULL")}
    known |= {r[0] for r in db.execute("SELECT audio_raw FROM notes WHERE audio_raw IS NOT NULL")}
    known_text = {(r[0], r[1]) for r in db.execute("SELECT created_at, raw_transcript FROM notes WHERE audio IS NULL")}
    added = 0
    for md in sorted(notes_dir.glob("[0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9].md")):
        for n in parse_markdown(md.stem, md.read_text(errors="replace")):
            if n["audio"] in known or (not n["audio"] and (n["created_at"], n["raw_transcript"]) in known_text):
                continue
            audio_path = notes_dir / "audio" / n["audio"] if n["audio"] else None
            raw = n["audio"] and _raw_twin(audio_path)
            add_note(db, **n, audio_raw=raw, source="import", auto_done=1,
                     duration=duration_of(audio_path) if audio_path and audio_path.exists() else None)
            known.add(n["audio"])
            added += 1
    audio_dir = notes_dir / "audio"
    for f in sorted(audio_dir.glob("*")) if audio_dir.is_dir() else []:
        if f.name in known or ".raw." in f.name or f.suffix not in (".opus", ".wav") or not (s := AUDIO_STEM.match(f.name)):
            continue
        add_note(db, created_at="{}-{}-{}T{}:{}:{}".format(*s.groups()), audio=f.name, audio_raw=_raw_twin(f),
                 duration=duration_of(f), status="failed", error="Not transcribed", source="import", auto_done=1)
        added += 1
    return added


def _raw_twin(audio_path: Path):
    """The original-audio file that the relay saves next to the denoised one, if it exists."""
    raw = audio_path.with_name(audio_path.stem + ".raw.opus")
    return raw.name if raw.exists() else None
