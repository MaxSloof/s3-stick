# /// script
# dependencies = ["pyserial", "bleak"]
# ///
"""Lets the stick reach the relay on this computer over USB or Bluetooth, without Wi-Fi.

The stick sends its /stream requests here instead of over Wi-Fi; this forwards each to the relay and sends the
reply back, which the stick types as a keyboard. lib/bridge/bridge.h describes the messages.
USB needs the stick's serial port: Settings > Serial: On. Bluetooth needs the stick paired with this computer.

Usage: uv run server/bridge.py [relay URL, default http://127.0.0.1:8787]
"""
import asyncio
import http.client
import queue
import re
import sys
import threading
import time
import urllib.error
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TOKEN = re.search(r'#define\s+STICK_TOKEN\s+"([^"]+)"', (ROOT / "include/secrets.h").read_text()).group(1)
ESPRESSIF_USB_VENDOR = 0x303A
STICK_NAME = "PathosDictator"
LINK_RX = "6e400002-b5a3-f393-e0a9-e50e24dcca9e"  # we write
LINK_TX = "6e400003-b5a3-f393-e0a9-e50e24dcca9e"  # the stick notifies
REQUEST = re.compile(rb"POST (\d+) (\d+) (/stream\?[!-~]+)")
MAX_BODY = 64 * 1024  # the relay's own limit for a segment
MAX_DATA = 4096  # per DATA message; the stick rejects more


class Tunnel:
    """One link to the stick: turns its requests into HTTP requests to the relay, one at a time."""

    def __init__(self, send, relay: str):
        self.lock = threading.Lock()  # the heartbeat and the replies come from different threads
        self._send, self.relay, self.buf = send, relay, bytearray()

    def send(self, data: bytes):
        with self.lock:
            try:
                self._send(data)
            except Exception as e:  # the link broke: the reconnect loop notices, and the stick retries
                print(f"sending to the stick: {e!r}")

    def feed(self, data: bytes):
        self.buf += data
        while (end := self.buf.find(b"\n")) >= 0:
            m = REQUEST.fullmatch(self.buf[:end])
            if not m or int(m[2]) > MAX_BODY:  # the stick's log lines, or the tail of something cut off
                del self.buf[:end + 1]
                continue
            size = int(m[2])
            if len(self.buf) < end + 1 + size:
                return  # the rest of the body is still coming
            body = bytes(self.buf[end + 1:end + 1 + size])
            del self.buf[:end + 1 + size]
            self.forward(int(m[1]), m[3].decode(), body)

    def forward(self, no: int, path: str, body: bytes):
        """Sends DATA only for a 200, like the stick's HTTP path, so an error text never gets typed."""
        status = -1
        req = urllib.request.Request(self.relay + path, body, {
            "Authorization": f"Bearer {TOKEN}", "Content-Type": "application/octet-stream"})
        try:
            with urllib.request.urlopen(req, timeout=600) as r:  # a long note takes a while
                while chunk := r.read1(MAX_DATA):  # each sentence as soon as the relay sends it
                    self.send(b"DATA %d %d\n%s" % (no, len(chunk), chunk))
                status = r.status  # only now: a reply that broke off halfway stays -1
        except urllib.error.HTTPError as e:
            status = e.code
        except (OSError, http.client.HTTPException) as e:
            print(f"relay: {e}")
        self.send(b"END %d %d\n" % (no, status))

    def heartbeat(self, alive):
        while alive():
            self.send(b"HI\n")
            time.sleep(1)


def usb(relay: str):
    import serial
    from serial.tools.list_ports import comports

    while True:
        port = next((p.device for p in comports() if p.vid == ESPRESSIF_USB_VENDOR), None)
        if not port:
            time.sleep(2)
            continue
        try:
            ser = serial.Serial()
            ser.port, ser.timeout = port, 0.1
            # RTS stays off: the esptool-style DTR/RTS toggle reboots the stick into download mode.
            ser.dtr, ser.rts = True, False
            ser.open()
            print(f"USB: connected on {port}")
            tunnel = Tunnel(ser.write, relay)
            threading.Thread(target=tunnel.heartbeat, args=(lambda: ser.is_open,), daemon=True).start()
            with ser:
                while True:
                    tunnel.feed(ser.read(4096))
        except (serial.SerialException, OSError) as e:
            print(f"USB: {e}")
            time.sleep(2)


async def ble(relay: str):
    from bleak import BleakClient, BleakScanner
    from bleak.exc import BleakError

    loop = asyncio.get_running_loop()
    while True:
        # shortcut: finds the stick by its advertising, which stops while two computers are connected to it.
        device = await BleakScanner.find_device_by_name(STICK_NAME, timeout=10)
        if not device:
            continue
        try:
            # Not Windows' cached list of services: it may be from before the stick had the bridge's.
            async with BleakClient(device, winrt={"use_cached_services": False}) as client:
                piece = client.mtu_size - 3

                def send(data: bytes):
                    for at in range(0, len(data), piece):
                        asyncio.run_coroutine_threadsafe(
                            client.write_gatt_char(LINK_RX, data[at:at + piece], response=True), loop).result(10)

                tunnel, inbox = Tunnel(send, relay), queue.Queue()
                # The tunnel blocks while the relay works, so it runs outside the event loop that carries the radio.
                threading.Thread(target=lambda: [tunnel.feed(d) for d in iter(inbox.get, None)], daemon=True).start()
                await client.start_notify(LINK_TX, lambda _, data: inbox.put(bytes(data)))
                threading.Thread(target=tunnel.heartbeat, args=(lambda: client.is_connected,), daemon=True).start()
                print(f"Bluetooth: connected to {device.address}")
                while client.is_connected:
                    await asyncio.sleep(1)
                inbox.put(None)
        except (BleakError, OSError, TimeoutError) as e:
            print(f"Bluetooth: {e}")
        await asyncio.sleep(2)


if __name__ == "__main__":
    relay_url = sys.argv[1] if len(sys.argv) > 1 else "http://127.0.0.1:8787"
    threading.Thread(target=usb, args=(relay_url,), daemon=True).start()
    print(f"Bridge to {relay_url}: waiting for the stick on USB and Bluetooth")
    asyncio.run(ble(relay_url))
