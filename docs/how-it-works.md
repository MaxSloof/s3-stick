# From speech to typed text

Both directions are streamed: the stick sends the audio, compressed, every second while you speak, and the relay sends the text back a sentence at a time.

```
mic ──► PCM ring ──► Opus encoder ──► byte ring ──► upload ──► relay decodes ──► transcribe ──► LLM writes ──► stick types
        (16 s)       (20 ms frames)   (5 min)       (each      and joins the     (0.1-0.3 s)    sentence 1 ──► types 1
                                                    second)    segments                         sentence 2 ──► types 2
```

## 1. Recording (stick)

- The audio is 16,000 samples per second of 2 bytes each: 32 KB/s.
- The mic driver fills 100 ms blocks in the background. The main loop keeps two blocks queued, so there is no gap when one is full.
- The blocks go into PSRAM, the ESP32's external memory, used as a ring that holds 16 s. New audio may only overwrite audio the encoder has already used.

## 2. Encoding (stick)

Opus cuts the audio into 20 ms frames and describes each one in about 60 bytes, so 24 kbit/s (~3 KB/s) replaces 32 KB/s. For speech it uses the SILK coder; the speech-to-text model gets the audio back at 16 kHz.

- `encoderMain` in `src/main.cpp` does this in its own task on core 0, next to the Wi-Fi stack and below its priority. The main loop on core 1 stays free to feed the mic.
- The settings are `OPUS_BITRATE` (24 kbit/s) and `OPUS_COMPLEXITY` (2). Measured on the stick, that takes 54% of one core at 160 MHz, 38% at 240 MHz and 100% at 80 MHz, which can't keep up. So the clock is raised to `RECORDING_MHZ` (160) while recording, if it was lower, and put back afterwards. [bench/opus_bench.cpp](../bench/opus_bench.cpp) measures this.
- The packets go into a second ring of 1 MB (about 5 minutes), each behind a 2-byte length. This is what holds the audio when Wi-Fi is gone, 10 times longer than raw audio would last.
- The first 200 ms and the last 350 ms are never encoded: the codec's start-up noise and the button click.

## 3. Upload (stick to relay)

A separate FreeRTOS task (`uploadTask`) sends the packets while you record, so a slow request never holds up the main loop, which has to hand the mic driver a new block every 100 ms.

- Once about 0.7 s of packets is waiting, or a second has passed, it POSTs them to `/stream?id=…&seq=…&codec=opus`. The id names the recording; `seq` numbers the segments. Up to 8 KB go in one request when it is catching up after a Wi-Fi dropout, and a segment always holds whole packets.
- It keeps one connection open for the whole recording (HTTP keep-alive), instead of connecting again every second.
- The relay writes each segment to `recordings/streams/<id>/` before it answers. The stick only moves on after that answer; if it doesn't come, it sends the same segment again, and the relay ignores a number it already has.
- When you stop, the stick waits until the encoder has finished, sends what is left with `final=1`, and the relay joins the segments. `server/ogg_opus.py` wraps the packets in an Ogg Opus file and `ffmpeg` decodes it to 16 kHz PCM, which goes to the speech-to-text model. The reply to that last request is the text.

In Note mode, the relay saves the audio first and answers right after transcribing. It cleans up and writes the note after that, so the stick doesn't wait for it.

## 4. Text back (relay to stick, Keyboard mode)

- `llama-server` sends its reply in small pieces while it generates them. `server/cleanup.py` joins them into sentences, checks each one against the words you said, converts clock times, and puts file names between Markdown backticks.
- `server/relay.py` sends each sentence straight away as an HTTP chunk: its length, then the text. A chunk of length 0 means "done", so the stick can tell a finished reply from a lost connection.
- `TypingStream` in `src/main.cpp` gets the data as it arrives. It types up to the last space, because a network packet can end halfway through a word or a character like `é`.

Typed text can't be taken back, so a correction only works within one recording.

## Why the audio is streamed

For dictation it gains little: on the home network, uploading 10 s of audio after you stop should take well under a second (the `upload …s` in the relay log for `/transcribe`). It is what makes long notes possible, because they no longer have to fit in the buffer, and Opus makes a Wi-Fi dropout of 5 minutes survivable instead of 3 or less. See [recording-pipeline.md](recording-pipeline.md).

Long transcripts are cleaned up in pieces of about 1000 words (`clean_up_long` in `server/relay.py`), because the LLM's context has to hold the transcript and its cleaned copy.
