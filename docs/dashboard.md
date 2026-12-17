# The notes dashboard

A web page for the notes recorded in Note mode. You can play each recording, read the transcript (cleaned up or as heard), give it a title and a category, see who said what, and look at its details.

```
stick ──► relay.py ──► notes/audio/*.opus      (the recording, twice)
             │    └──► notes/YYYY-MM-DD.md     (as before)
             └───────► notes/notes.db ◄──────── dashboard.py ◄──── browser
                         (SQLite)                 ├─ worker: transcribe, speakers, title
                                                  └─ audio.cpp (:8080), llama-server (:8081)
```

## Running it

`server/start.sh` starts it next to the relay. Open <http://127.0.0.1:8788>. On its own:

```bash
python3 server/dashboard.py
```

- **Speaker separation** needs two Python packages and two models (34 MB): `pip3 install sherpa-onnx numpy` (or let `start.sh` use `uv`, which needs no install), then `server/get_speaker_models.sh`. Without them, the rest works and the page says what's missing.
- **From another computer or phone:** `DASHBOARD_HOST=0.0.0.0 DASHBOARD_PASSWORD=<something> python3 server/dashboard.py`. The browser asks for the password (any user name). It refuses to listen on the network without one, because the notes are private. The password goes over plain HTTP, so keep it to your home network or a VPN such as WireGuard or Tailscale.
- **Existing notes:** at each start it imports what's in `notes/*.md` and `notes/audio/` that isn't in the database yet. A recording whose transcription failed has audio but no Markdown line; it shows up as "Not transcribed", with a button to transcribe it.

## What happens to a note

1. The relay saves the audio as before, and now a second copy: `<time>.raw.opus`, the audio exactly as the speech recogniser got it. With the Opus stream that's simply the stick's own packets in an Ogg file, so it costs nothing to make. The denoised `<time>.opus` is nicer to listen to, but the README explains that the filter ruined the Dutch transcription, so everything the dashboard sends to the recogniser comes from the raw copy.
2. The relay adds a row to `notes/notes.db` (status `transcribing`), fills in the raw transcript (`cleaning`), then the cleaned text (`ready`). If transcription fails, the row says so (`failed`) instead of the note silently going missing.
3. Within 3 seconds the dashboard's worker sees the new note. It asks the LLM for a title, and for notes of 20 s or longer (`AUTO_SPEAKERS_MIN_SECONDS`) it separates the speakers.

The Markdown files are still written, so nothing that reads them breaks. But edits made in the dashboard (titles, categories, names) live only in the database.

## Why SQLite

A database server like Postgres is a separate program to install, run and back up. SQLite is a library: the database is one file, `notes/notes.db`, and Python has it built in. Back it up by copying the `notes/` folder.

Two programs write to it, the relay and the dashboard. SQLite allows one writer at a time. In WAL mode ("write-ahead log") readers never wait for writers, and with a busy timeout a second writer waits a moment instead of failing. Our writes take milliseconds, so they never notice each other.

## Speaker separation, step by step

This is called *diarization*: answering "who spoke when". It is a separate problem from speech recognition, and Parakeet doesn't do it. `server/diarize.py` uses [sherpa-onnx](https://github.com/k2-fsa/sherpa-onnx), which runs small neural networks on the CPU through ONNX Runtime, without PyTorch (which would be gigabytes).

1. **Segmentation** (pyannote 3.0, 6 MB). A model looks at the audio through a 10-second window and, for every ~17 ms, says which of up to 3 voices in that window is speaking. The window slides along the whole recording. The result is stretches of speech that each belong to a single voice.
2. **Voiceprints** (WeSpeaker ResNet34, 26 MB). For each stretch, a second model makes an *embedding*: 256 numbers that describe the voice, not the words. Two stretches by the same person give vectors that point in nearly the same direction. This works whatever the language, so Dutch and English mixed is fine.
3. **Clustering.** Stretches whose voiceprints are close are put in one group, and each group is a speaker. If you choose the number of speakers, it makes exactly that many groups. With "Find out", it keeps merging the closest groups until the closest two are further apart than a threshold (`SPEAKER_THRESHOLD`, 0.7). I tested it on a 4-speaker recording and a 1-speaker clip: anything from 0.6 to 0.9 got both right, while 0.5 found 5 speakers in the 4-speaker recording.
4. **Turns.** `turns()` joins the stretches into turns, i.e. what one person says before someone else talks. It drops "mm-hm"s shorter than 0.8 s and remarks said over someone else into the turn around them, and numbers the speakers in the order they first speak.
5. **Words per turn.** The diarization only gives times, and Parakeet's transcript has no timestamps to match them with. So the dashboard cuts the recording at each speaker change, halfway into the pause, and sends each piece to the speech recogniser separately. The cuts cover the whole recording, so no word falls between two pieces. Each piece is then cleaned up by the LLM like a normal note.

Measured here (a server CPU, 4 threads), the models took 7 s for 57 s of audio. Each turn then costs a transcription and a cleanup, so a meeting takes a while: that's why it runs in the background.

**When it goes wrong:** two people with similar voices may be merged, and one person may be split in two when they move away from the mic or the room is noisy. If you know how many people spoke, choose that number next to "Separate speakers again": that's the most effective fix. Rename speakers by clicking their name. The names are stored per note.

## The worker and the jobs table

Transcribing or separating the speakers of a long note takes from seconds to minutes. A web request shouldn't wait that long, so the page doesn't do it directly. A click adds a row to the `jobs` table, a single worker thread in `dashboard.py` does the jobs one at a time, and the page checks every 2 seconds while a job is running. The progress ("transcribing turn 3 of 12") is written to the job's row. Because the queue is a table, a restart loses nothing: a job that was running is started again.

One worker on purpose: the speech recogniser and the LLM do one thing at a time anyway, so running more jobs at once wouldn't finish them sooner.

## The web page

`server/dashboard/index.html` is one file of HTML, CSS and plain JavaScript, with no framework or build step. It talks to a small JSON API:

| Request | What |
|---|---|
| `GET /api/notes?q=…&category=…` | The list, newest first, with a snippet instead of the full text |
| `GET /api/notes/<id>` | One note with turns, jobs and file sizes |
| `PATCH /api/notes/<id>` | `{"title", "category", "speaker_names"}` |
| `POST /api/notes/<id>/jobs` | `{"kind": "transcribe" \| "speakers" \| "title", "speakers": 0-10}` |
| `DELETE /api/notes/<id>` | Moves the audio to `notes/trash/`, with the note as JSON next to it |
| `GET /audio/<id>` | The denoised audio; `?original=1` the raw copy, `?download=1` as a download |

- **Seeking** in the player needs *range requests*: the browser asks for "bytes 50000 to 60000" instead of the whole file. Python's simple HTTP server doesn't do that, so `send_file` does.
- **Safari:** browsers that can't play Ogg Opus get `?fmt=m4a`, an AAC copy that ffmpeg makes once and keeps in `notes/.cache/`.
- **Another website** open in the same browser could try to send requests to the dashboard (cross-site request forgery). Every change must carry an `X-Notes: 1` header. A browser only lets another site send a custom header after asking this server first, and this server never says yes.
- **Keys:** `/` search, `j`/`k` next/previous note, space play/pause.

## Tests

```bash
python3 server/test_notes.py
```

These cover the Markdown import, the database helpers, and how speaker segments become turns. They need no models or ffmpeg.
