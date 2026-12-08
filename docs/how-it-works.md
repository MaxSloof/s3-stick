# From speech to typed text

Both directions are streamed: the stick sends the audio every second while you speak, and the relay sends the text back a sentence at a time.

```
record ──► send each second ──► you stop: send ──► transcribe ──► LLM writes ──► stick types
           while recording      the last bit       (0.1-0.3 s)    sentence 1 ──► types 1
                                                                  sentence 2 ──► types 2
```

## 1. Recording (stick)

- The audio is 16,000 samples per second of 2 bytes each: 32 KB/s.
- The mic driver fills 100 ms blocks in the background. The main loop keeps two blocks queued, so there is no gap when one is full.
- The blocks go into PSRAM, the ESP32's external memory, used as a ring: 3 minutes (5.8 MB). New audio may only overwrite audio the relay has confirmed, so the ring only fills up when Wi-Fi can't keep up.

## 2. Upload (stick to relay)

A separate FreeRTOS task (`uploadTask` in `src/main.cpp`) sends the audio while you record, so a slow request never holds up the main loop, which has to hand the mic driver a new block every 100 ms.

- Once a second of audio is waiting, it POSTs it to `/stream?id=…&seq=…`. The id names the recording; `seq` numbers the segments. Up to 4 s go in one request when it is catching up after a Wi-Fi dropout.
- It keeps one connection open for the whole recording (HTTP keep-alive), instead of connecting again every second.
- The relay writes each segment to `recordings/streams/<id>/` before it answers. The stick only moves on after that answer; if it doesn't come, it sends the same segment again, and the relay ignores a number it already has.
- The last 350 ms are held back while recording, since they may contain the button click. When you stop, the stick trims them and sends what is left with `final=1`. The relay joins the segments and transcribes them; its reply to that last request is the text.

In Note mode, the relay saves the audio first and answers right after transcribing. It cleans up and writes the note after that, so the stick doesn't wait for it.

## 3. Text back (relay to stick, Keyboard mode)

- `llama-server` sends its reply in small pieces while it generates them. `server/cleanup.py` joins them into sentences, checks each one against the words you said, converts clock times, and puts file names between Markdown backticks.
- `server/relay.py` sends each sentence straight away as an HTTP chunk: its length, then the text. A chunk of length 0 means "done", so the stick can tell a finished reply from a lost connection.
- `TypingStream` in `src/main.cpp` gets the data as it arrives. It types up to the last space, because a network packet can end halfway through a word or a character like `é`.

Typed text can't be taken back, so a correction only works within one recording.

## Why the audio is streamed

For dictation it gains little: on the home network, uploading 10 s of audio after you stop should take well under a second (the `upload …s` in the relay log for `/transcribe`). It is what makes long notes possible, because they no longer have to fit in the buffer. See [recording-pipeline.md](recording-pipeline.md).

Long transcripts are cleaned up in pieces of about 1000 words (`clean_up_long` in `server/relay.py`), because the LLM's context has to hold the transcript and its cleaned copy.
