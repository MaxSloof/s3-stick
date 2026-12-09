# Recording & note-taking pipeline (design, not built yet)

Long recordings (notes, meetings) from the stick, transcribed on my GPU server when it's on and on the Mistral API when it isn't, organised in Speakr. Pick this up once dictation-to-keyboard is finished.

## Architecture

```
stick ──Wi-Fi──▶ lean backend (always on, small VPS)
                  ├─ receiver     (Go/Rust): takes the chunks, saves them durably, closes the file
                  ├─ asr-proxy    (Go/Rust): GPU box up? → WhisperX, otherwise → Mistral
                  └─ Speakr       (Docker, unmodified): watch folder in, asr-proxy as its ASR backend
                                        │
                        GPU server (WhisperX) ◀─ only when it's on, woken with Wake-on-LAN
```

The stick only ever talks to the receiver. It doesn't know the GPU server or Mistral exist.

## Components

### Stick firmware
- Encode with Opus at 12–16 kbit/s (~2 KB/s). Raw 16 kHz PCM is 32 KB/s.
- Show a recording indicator (screen or LED). It's the consent signal for meetings.

#### Streaming while recording

Built (Dec 2026) against the current relay, as described in [how-it-works.md](how-it-works.md#2-upload-stick-to-relay). The plan was:

- Send each 100 ms chunk over Wi-Fi while recording; don't upload after the recording ends.
- Upload from a separate FreeRTOS task. The mic driver has only 200 ms queued, so a Wi-Fi hiccup in the main loop would leave a gap in the recording.
- Use the PSRAM buffer as a ring between the mic and the upload. At 60 s of raw audio, it also bridges short Wi-Fi drops.
- Relay changes: accept a body of unknown length, write it to disk as it comes in, and raise the 60 s limit (`MAX_BYTES`).
- Split long transcripts before the LLM cleanup. Its 8192-token context has to hold the transcript and the cleaned copy, which is enough for roughly 15 minutes of speech (an estimate, not measured).

#### Opus on the stick

Built (Dec 2026): the stream is Opus, as described in [how-it-works.md](how-it-works.md#2-encoding-stick). Research: [Opus streaming and CPU speed](https://claude.ai/artifact/3cKNE1ksas55BRvWMuhcKZ).

Encoder load on the stick, 16 kHz speech, one core (`bench/opus_bench.cpp`, measured 9 Dec 2026):

| Clock | Complexity 0, 24 kbit/s | Complexity 2, 24 kbit/s | Complexity 5 | Complexity 8 or 10 |
|---|---|---|---|---|
| 240 MHz | 30% | 38% | 60% | 89% |
| 160 MHz | 41% | 54% | 86% | 130% |
| 80 MHz | 74% | 100% | 164% | 254% |

- Chosen: complexity 2, 24 kbit/s, 160 MHz while recording. 16 kbit/s costs the same CPU (29% against 30% at complexity 0), so the choice between them is about transcription quality; see the open question below.
- The packets are 2-byte length + Opus packet, one per 20 ms. The same format can be written to flash for the offline mode.
- Not measured yet: battery use while recording, and the encoder next to Bluetooth and a Wi-Fi dropout. The encoder logs failed frames, its unused stack and free internal RAM on the dev build's serial port after each recording.

#### Offline mode (to investigate)

Record notes on the stick without Wi-Fi, store them in flash as Opus, and upload them when the relay is reachable again.

- Delete a recording only after the server confirms it has been saved.
- Cap the length (see the table) and show the time left on screen.
- Write to flash every few seconds, so a crash or an empty battery loses only the last bit.
- Partition table: needs a custom one. The current table has only 1.5 MB for data, and `large_ffat_8MB.csv` no longer works: its firmware slots are 1.25 MB and the firmware is now 1.9 MB. The stick is flashed over USB, so it doesn't need the second firmware slot: one slot of 2.5 MB leaves about 5.4 MB for recordings.

To find out first:
- How much flash does the encoder take? About 0.65 MB, on top of today's 1.9 MB firmware. It encodes in real time (see above).
- Does Opus at 12–16 kbit/s hurt the Dutch transcription? Test it on the Mac with existing recordings: encode with `ffmpeg`, then transcribe. Denoising already ruined it once.
- How does the stick know the time of a note without Wi-Fi?
- How much battery does it save compared with streaming?

| Format (5.4 MB flash) | Rate | Fits |
|---|---|---|
| Raw PCM 16 kHz | 32 KB/s | ~2.8 min |
| IMA ADPCM | 8 KB/s | ~11 min |
| Opus 16 kbit/s | 2 KB/s | ~45 min |
| Opus 12 kbit/s | 1.5 KB/s | ~60 min |

PSRAM (8 MB) is lost on power loss or a crash, so it's only for buffering, never for keeping a recording.

### receiver
- Accepts the chunk stream from the stick. Each chunk carries a recording id and sequence number, so a dropped connection can resume and duplicates can be ignored.
- Writes chunks to disk **before** doing anything else. Transcription is retryable; audio loss is not.
- When a recording ends: assemble the file and move it into Speakr's watch ("black hole") folder. Speakr's REST API with an API token is the alternative.
- Passes a mode flag through: `dictate` / `note` / `meeting`, plus `never_cloud`.
- Authenticates the stick (per-device token). This is a public endpoint.

### asr-proxy
- Gives Speakr (and dictation) a single transcription endpoint. Its API must match what Speakr expects from a "custom ASR webservice". **Check that format first.**
- Routing:
  - **dictate**: GPU box up *and* model loaded → WhisperX; otherwise Mistral right away. Latency matters, and a cold model load takes tens of seconds.
  - **note / meeting**: queue for the GPU box (send Wake-on-LAN), wait up to N hours, then fall back to Mistral.
  - **never_cloud**: wait for the GPU box, never fall back.
- Converts WhisperX and Mistral output (timestamps, speaker labels) into one format, so Speakr can't tell which one ran.
- Health check against the GPU box decides the route; don't rely on a static flag.

### Speakr
- Self-hosted, AGPL-3.0, Docker. Was v0.11.11 in Dec 2026. https://github.com/murtaza-nasir/speakr
- Folders, smart tags (each with its own summary prompt), automatic summaries, action items, speaker diarization, semantic search and chat ("Inquire Mode").
- Automated export when a recording finishes: maybe usable to write notes into the Obsidian vault.
- Check its RAM use before choosing a small VPS. Inquire Mode adds embeddings.

### GPU server
- WhisperX (diarization needs it). Needs Wake-on-LAN enabled in BIOS and on the network card.

## Open questions
- Speakr's custom ASR API format, and whether it already has a fallback between backends.
- Does the Mistral transcription model I'd use do diarization?
- Battery: can the stick record a 1-hour meeting with Wi-Fi on? Measure it.
- Mic quality across a meeting table: record a real meeting as raw audio and run it through WhisperX before building all of this.
- Dictation path: does it also go through receiver → asr-proxy, or straight to an STT API?
- Go or Rust for the two services.

## Legal notes
- NL/BE: recording a conversation you take part in is legal without consent. DE/FR: you need everyone's consent.
- Work meetings fall under GDPR: tell people, and check employer policy. Mistral (EU) processes the audio on fallback; use `never_cloud` when people haven't agreed to that.
- Saying "I'm recording this for notes, OK?" at the start covers all of these.
