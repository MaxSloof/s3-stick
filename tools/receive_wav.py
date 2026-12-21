# /// script
# dependencies = ["pyserial"]
# ///
"""Saves every recording the stick sends (Settings > Serial: On) over USB serial as a WAV file.

Usage: uv run tools/receive_wav.py [port]
"""
import glob
import sys
import time
import wave
from pathlib import Path

import serial

SAMPLE_RATE = 16000
OUT_DIR = Path(__file__).resolve().parent.parent / "recordings"

port = sys.argv[1] if len(sys.argv) > 1 else (glob.glob("/dev/cu.usbmodem*") or sys.exit("No stick found"))[0]

ser = serial.Serial()
ser.port = port
ser.timeout = 5
# DTR on tells the stick someone is listening. RTS stays off: the esptool-style DTR/RTS
# toggle is what reboots the stick into download mode.
ser.dtr = True
ser.rts = False
ser.open()
OUT_DIR.mkdir(exist_ok=True)
print(f"Listening on {port}, saving to {OUT_DIR}")

while True:
    line = ser.readline().decode(errors="replace").strip()
    if not line.startswith("WAV "):
        if line:
            print("stick:", line)
        continue
    size = int(line.split()[1])
    pcm = ser.read(size)
    if len(pcm) != size:
        print(f"Incomplete transfer: got {len(pcm)} of {size} bytes, skipped")
        continue
    path = OUT_DIR / time.strftime("rec-%Y%m%d-%H%M%S.wav")
    with wave.open(str(path), "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(SAMPLE_RATE)
        w.writeframes(pcm)
    print(f"Saved {path.name} ({size / 2 / SAMPLE_RATE:.1f}s)")
