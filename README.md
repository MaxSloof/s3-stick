# StickS3 dictation and voice notes

Firmware for an M5Stack StickS3 (ESP32-S3) with two modes, switched with a click on button B:

Record by holding A while you speak, or tap A to start and press it again to stop.

- **Keyboard**: the stick types the transcription as a USB or Bluetooth keyboard. This is for a Windows work laptop that has no dictation of its own.
- **Note**: the audio and its transcript are saved on the server.

The stick streams 16 kHz audio, compressed with Opus, over Wi-Fi to `server/relay.py` while you speak. The relay transcribes it with a local audio.cpp server running Parakeet TDT 0.6B v3, which handles mixed Dutch and English. A local LLM (Gemma 3 4B) then removes filler words and applies self-corrections ("Tuesday, no, Wednesday"), and the stick types each sentence as soon as it is ready. [docs/how-it-works.md](docs/how-it-works.md) explains each step.

## Run the server (Mac)

```bash
server/start.sh
```

- This starts audio.cpp, `llama-server` and the relay, and Ctrl+C stops them. Model servers that already run are reused and left running.
- On the first run it installs whatever is missing with Homebrew and downloads the models (3.4 GB) to `~/models/`. audio.cpp builds from source, which takes a few minutes.
- The LLM is [this file](https://huggingface.co/ggml-org/gemma-3-4b-it-GGUF/blob/main/gemma-3-4b-it-Q4_K_M.gguf) (2.5 GB). Without it, you get the raw transcript.
- The cleanup sometimes changes the meaning. The raw transcript is in the relay's log, and below each note that was changed.
- The relay listens on `:8787`. Notes go to `notes/YYYY-MM-DD.md`, with denoised Opus audio in `notes/audio/` (this needs `ffmpeg`).
- Keep audiocpp_server and llama-server on 127.0.0.1. Only the relay, which checks the token, should be reachable from the LAN.

## Run it on the laptop you dictate into (Windows, no Wi-Fi)

The laptop runs the same relay, and the stick sends the audio over USB or Bluetooth instead of Wi-Fi. `server/bridge.py` passes it on to the relay, and the stick still types the text. The stick's top-right corner shows `USB` or `BLE` when it hears the bridge. Each recording stays on the link it started on.

```powershell
powershell -ExecutionPolicy Bypass -File server\start.ps1 -Backend vulkan   # or cpu (default), cuda
```

- On the first run it installs `llama-server`, `ffmpeg` and `uv` with winget, audio.cpp from its GitHub release (into `%LOCALAPPDATA%\audio.cpp\`), and downloads the models (3.4 GB) to `%USERPROFILE%\models\`. It needs the repo's `include/secrets.h`.
- **USB** needs the stick's serial port: Settings > Serial: On. While the bridge holds the port, the logs and WAV dump are off.
- **Bluetooth** needs the stick paired with the laptop. If the bridge can't find the link service, remove the stick in Windows' Bluetooth settings and pair it again. Windows can keep the stick's list of services from before this firmware. The bridge only finds the stick while it advertises, which it stops doing while two computers are connected to it.

## Build and flash

| Command | What |
|---|---|
| `pio run -t upload` | Flash the firmware |
| `pio test -e native` | Unit tests for the Alt-code text encoding, menu navigation and the bridge's messages |
| `python3 server/test_cleanup.py` | Unit tests for the transcript cleanup |
| `python3 server/test_bridge.py` | Tests for the USB/Bluetooth bridge against a fake relay |
| `python3 server/test_ogg_opus.py` | Tests for decoding the stick's Opus packets (needs `ffmpeg` with libopus) |
| `uv run tools/receive_wav.py <port>` | Save recordings that the stick sends over USB serial to `recordings/` (up to 16 s) |
| `pio run -e opus-bench -t upload` | Opus encoder benchmark at 240/160/80 MHz; results on the serial monitor ([bench/opus_bench.cpp](bench/opus_bench.cpp)) |

- **Flashing:** auto-reset doesn't work. Hold power for about 2 s until the green LED blinks, upload, then single-click power to boot. The stick stays in download mode until you do.
- **Secrets:** create `include/secrets.h` (gitignored) with `#define STICK_TOKEN "<random string>"`. The firmware and the relay both read it.
- **Bluetooth:** choose Settings > Computers > Pair new computer, then within 60 s pair "PathosDictator". If the computer or phone shows the same code as the stick, click A and accept there; if it asks for a code, enter the stick's. Two computers can be connected at once (`BT1`/`BT2`, numbered in the order they connected). A computer on the USB cable takes priority over Bluetooth.
- **Settings:** hold B. B click moves, A click selects, B hold goes back. Switch computer (selected on opening), manage paired computers and their layout, reconnect Wi-Fi or open its setup, turn Bluetooth off, and turn the USB serial port on (logs, WAV dump, the laptop bridge). Serial is off by default so a locked-down laptop sees only a keyboard. Changing it restarts the stick.
- **Wi-Fi:** optional, since the laptop bridge doesn't need it. From the settings screen, or when B is held during boot, the stick opens the `StickS3-Setup` access point. Its password and QR code are on the screen. Enter your Wi-Fi network and the server URL, e.g. `http://192.168.55.30:8787`.

## Gotchas

- **"Relay unreachable" after a recording** means the stick is on Wi-Fi but can't reach the relay: it isn't running, or the server address is wrong. While recording you just see the audio piling up ("Rec 40s, wait 12s"), for about 5 minutes. After you stop, the stick gives up when nothing gets through for 10 s. "Relay error 502" (or another number) means the relay answered with that HTTP status, and "No Wi-Fi" means the router is gone.
- **Port 8080:** another app with its own `llama-server` on 8080 (Toledo does this) makes the relay send your audio to the wrong model. `server/start.sh` refuses to start when something that answers `/props` is on 8080; quit that app first.
- **Host computer:** set `Win` or `Mac` under Settings > Computers; the stick can't detect it and remembers your choice per Bluetooth computer (and one for USB). `Win` types non-ASCII characters and the US-International dead keys (`` ' " ` ~ ^ ``) as Alt codes, turning NumLock on to do it. `Mac` expects the US International - PC layout and types accents and `€` with Option; other characters become `?`. On the plain US layout you get an extra space after each `` ' " ` ~ ^ ``.
- **5 V output is off:** the boost converter behind it whines audibly, on battery and on USB. For a Grove sensor, a Hat that needs 5 V, or IR, turn it on with `M5.Power.setExtOutput(true)` and expect the whine.
- **Audio noise:** the mic picks up hiss and an electrical whine at about 5.8 and 2.9 kHz, coming from the board. Software can't remove it at the source.
  - The relay filters the whine out of saved note audio.
  - Transcription gets the unfiltered audio, because filtering ruined the Dutch transcription.
- **Recording limits:**
  - Recordings have no length limit while Wi-Fi holds. The audio is sent every second; if Wi-Fi drops, the stick keeps about 5 minutes of audio until it's back ("Rec 40s, wait 12s"), then shows "Full".
  - While recording the CPU runs at 160 MHz if it was slower, because the Opus encoder needs it.
  - The first 200 ms and last 350 ms are trimmed, to drop the codec start-up and the button click.
  - A press on A shorter than 300 ms counts as a tap.

## To do

- [ ] Test the stick (Serial: Off) on the Windows laptop: Alt codes, NumLock handling and the US-International layout, over USB and Bluetooth (the IT policy may block pairing).
- [ ] Check whether the 200 ms start trim clips the first syllable. The mic is now always on, so 0–50 ms may be enough.
- [ ] Stop depending on the Mac's IP address, which changes (it has already gone from .5 to .30). Use an mDNS `.local` name, or move the relay to a fixed server.
- [ ] Remote access away from home: WireGuard on the stick, or a public relay with TLS.
- [ ] Save more than one Wi-Fi network (home plus phone hotspot).
- [x] Long notes, part 1: stream the audio while recording, which removes the 60 s cap. See [docs/recording-pipeline.md](docs/recording-pipeline.md#streaming-while-recording).
- [x] Encode the stream as Opus (24 kbit/s, complexity 2, 160 MHz while recording), from the numbers that `opus-bench` measured. See [docs/recording-pipeline.md](docs/recording-pipeline.md#opus-on-the-stick).
- [ ] Check that 16 kbit/s Opus doesn't hurt the Dutch transcription, then lower `OPUS_BITRATE`.
- [ ] Long notes, part 2: investigate an offline mode that stores notes on the stick as Opus and uploads them later. See [docs/recording-pipeline.md](docs/recording-pipeline.md#offline-mode-to-investigate).
- [ ] The rest of the pipeline for long notes and meetings: see [docs/recording-pipeline.md](docs/recording-pipeline.md).
