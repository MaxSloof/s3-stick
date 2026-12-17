"""Run with: python3 server/test_notes.py

Tests the notes database, the import of the Markdown notes, and how speaker segments become turns.
Needs no models, ffmpeg or servers.
"""
import tempfile
import unittest
from pathlib import Path

import notes_db
from diarize import turns

DAY = """- 09:15 Buy milk and call Lisa. ([audio](audio/20261216-091502.opus))
  - Raw: Um buy milk and and call Lisa.
- 18:30 (nothing heard) ([audio](audio/20261216-183011.opus))
- 21:00 Old note without audio.
"""


class Markdown(unittest.TestCase):
    def test_parses_notes_raw_lines_and_seconds_from_the_audio_name(self):
        notes = list(notes_db.parse_markdown("2026-12-16", DAY))
        self.assertEqual(len(notes), 3)
        self.assertEqual(notes[0], {"created_at": "2026-12-16T09:15:02", "transcript": "Buy milk and call Lisa.",
                                    "raw_transcript": "Um buy milk and and call Lisa.", "audio": "20261216-091502.opus"})
        self.assertEqual(notes[1]["transcript"], "")
        self.assertEqual(notes[1]["raw_transcript"], "")
        self.assertEqual(notes[2]["created_at"], "2026-12-16T21:00:00")
        self.assertIsNone(notes[2]["audio"])


class Import(unittest.TestCase):
    def setUp(self):
        self.dir = Path(tempfile.mkdtemp())
        (self.dir / "audio").mkdir()
        (self.dir / "2026-12-16.md").write_text(DAY)
        for name in ("20261216-091502.opus", "20261216-091502.raw.opus", "20261216-183011.opus",
                     "20261217-070000.opus"):  # the last one: transcription failed, so no Markdown line
            (self.dir / "audio" / name).write_bytes(b"")
        self.db = notes_db.connect(self.dir / "notes.db")

    def test_imports_once(self):
        self.assertEqual(notes_db.import_history(self.db, self.dir), 4)
        self.assertEqual(notes_db.import_history(self.db, self.dir), 0)

    def test_links_the_original_audio_and_flags_untranscribed_audio(self):
        notes_db.import_history(self.db, self.dir)
        rows = {r["created_at"]: r for r in self.db.execute("SELECT * FROM notes")}
        self.assertEqual(rows["2026-12-16T09:15:02"]["audio_raw"], "20261216-091502.raw.opus")
        self.assertIsNone(rows["2026-12-16T18:30:11"]["audio_raw"])
        orphan = rows["2026-12-17T07:00:00"]
        self.assertEqual((orphan["status"], orphan["error"]), ("failed", "Not transcribed"))

    def test_skips_notes_the_relay_already_added(self):
        notes_db.add_note(self.db, audio="20261216-091502.opus", audio_raw="20261216-091502.raw.opus")
        self.assertEqual(notes_db.import_history(self.db, self.dir), 3)

    def test_update_and_stats(self):
        note = notes_db.add_note(self.db, stats={"codec": "opus"})
        notes_db.update_note(self.db, note, title="Shopping", segments=[{"speaker": 1}])
        notes_db.merge_stats(self.db, note, transcribe_s=0.4)
        row = self.db.execute("SELECT * FROM notes WHERE id = ?", (note,)).fetchone()
        self.assertEqual(row["title"], "Shopping")
        self.assertEqual(row["segments"], '[{"speaker": 1}]')
        self.assertEqual(row["stats"], '{"codec": "opus", "transcribe_s": 0.4}')


class Turns(unittest.TestCase):
    def test_merges_one_speaker_and_numbers_by_first_appearance(self):
        t = turns([(0.5, 3.0, 4), (3.2, 5.0, 4), (6.0, 9.0, 0), (9.5, 12.0, 4)], duration=13)
        self.assertEqual([(x["start"], x["end"], x["speaker"]) for x in t], [(0.5, 5.0, 1), (6.0, 9.0, 2), (9.5, 12.0, 1)])

    def test_cuts_cover_the_whole_recording_without_overlap(self):
        t = turns([(0.5, 3.0, 0), (4.0, 6.0, 1), (7.0, 9.0, 0)], duration=10)
        self.assertEqual([(x["cut_start"], x["cut_end"]) for x in t], [(0.0, 3.5), (3.5, 6.5), (6.5, 10)])

    def test_short_bits_and_interjections_go_to_the_turn_before(self):
        # A 0.4 s "mm-hm" by speaker 1, and a remark said entirely over speaker 0's turn.
        t = turns([(0.0, 5.0, 0), (5.2, 5.6, 1), (5.8, 9.0, 0), (6.0, 7.5, 2), (9.5, 12.0, 1)], duration=12)
        self.assertEqual([(x["start"], x["end"], x["speaker"]) for x in t], [(0.0, 9.0, 1), (9.5, 12.0, 2)])

    def test_short_turn_at_the_start_joins_its_own_speaker(self):
        t = turns([(0.0, 2.0, 0), (2.1, 2.5, 1), (2.6, 5.0, 0)], duration=5)
        self.assertEqual(len(t), 1)

    def test_nothing_heard(self):
        self.assertEqual(turns([], duration=4), [])


if __name__ == "__main__":
    unittest.main()
