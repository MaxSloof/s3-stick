# From speech to typed text

The audio is not streamed: the stick uploads it in one go when you stop recording. The text coming back is.

```
record ──► upload all audio ──► transcribe ──► LLM writes ──► stick types
           (after you stop)     (0.1-0.3 s)    sentence 1 ──► types 1
                                               sentence 2 ──► types 2
```

## 1. Recording (stick)

- The audio is 16,000 samples per second of 2 bytes each: 32 KB/s.
- The mic driver fills 100 ms blocks in the background. The main loop keeps two blocks queued, so there is no gap when one is full.
- The blocks go into PSRAM, the ESP32's external memory. The buffer holds 60 s (1.9 MB), which is why recordings stop there.

## 2. Upload (stick to relay)

When you stop, the stick trims the start and end and sends the rest as one HTTP POST. The relay transcribes it once everything is in.

In Note mode, the relay saves the audio first and answers right after transcribing. It cleans up and writes the note after that, so the stick doesn't wait for it.

## 3. Text back (relay to stick, Keyboard mode)

- `llama-server` sends its reply in small pieces while it generates them. `server/cleanup.py` joins them into sentences, checks each one against the words you said, converts clock times, and puts file names between Markdown backticks.
- `server/relay.py` sends each sentence straight away as an HTTP chunk: its length, then the text. A chunk of length 0 means "done", so the stick can tell a finished reply from a lost connection.
- `TypingStream` in `src/main.cpp` gets the data as it arrives. It types up to the last space, because a network packet can end halfway through a word or a character like `é`.

Typed text can't be taken back, so a correction only works within one recording.

## Why the audio isn't streamed

For dictation it would gain little: transcription is fast, so only the upload time would be saved (`upload …s` in the relay's log). For long notes it is needed, because they don't fit in the buffer. See [recording-pipeline.md](recording-pipeline.md).
