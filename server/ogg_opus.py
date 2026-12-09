"""Turns the Opus packets that the stick streams into 16 kHz PCM.

The stick sends bare Opus packets, each behind a 2-byte length (little-endian), because that is all an
encoder produces. Decoders want a container, so this wraps the packets in an Ogg Opus file (RFC 7845),
which ffmpeg, already needed for the note audio, can decode.
"""
import struct
import subprocess

SERIAL = 0x53335354  # any number; one stream per file
INPUT_RATE = 16000  # only informational in an Ogg Opus file; the decoder always produces 48 kHz
FRAME_GRANULES = 960  # a 20 ms frame, in the 48 kHz units that Ogg Opus positions use, whatever the input rate
PRE_SKIP = 312  # encoder delay at 16 kHz (104 samples) in 48 kHz units; the decoder drops this much from the start
MAX_PACKET = 1275  # the largest Opus packet there is


def _crc_table():
    table = []
    for i in range(256):
        r = i << 24
        for _ in range(8):
            r = ((r << 1) ^ 0x04C11DB7) if r & 0x80000000 else r << 1
        table.append(r & 0xFFFFFFFF)
    return table


_CRC = _crc_table()


def _crc(data: bytes) -> int:
    crc = 0
    for b in data:
        crc = ((crc << 8) & 0xFFFFFFFF) ^ _CRC[(crc >> 24) ^ b]
    return crc


def _page(flags: int, granule: int, seq: int, packets: list) -> bytes:
    """One Ogg page. Each packet is cut into 255-byte lacing values, the last one shorter (maybe 0)."""
    lacing = bytearray()
    for p in packets:
        lacing += b"\xff" * (len(p) // 255) + bytes([len(p) % 255])
    assert len(lacing) <= 255
    head = b"OggS" + struct.pack("<BBqIIIB", 0, flags, granule, SERIAL, seq, 0, len(lacing)) + bytes(lacing)
    body = b"".join(packets)
    crc = _crc(head + body)
    return head[:22] + struct.pack("<I", crc) + head[26:] + body


def split_packets(data: bytes) -> list:
    """The stick's framing: [u16 length][packet] repeated. Stops at the first piece that doesn't fit."""
    packets, at = [], 0
    while at + 2 <= len(data):
        (n,) = struct.unpack_from("<H", data, at)
        if not 0 < n <= MAX_PACKET or at + 2 + n > len(data):
            break
        packets.append(data[at + 2 : at + 2 + n])
        at += 2 + n
    return packets


def wrap(packets: list) -> bytes:
    """An Ogg Opus file: the two header pages, then the audio, 25 packets (0.5 s) to a page."""
    head = b"OpusHead" + struct.pack("<BBHIhB", 1, 1, PRE_SKIP, INPUT_RATE, 0, 0)
    vendor = b"s3-stick"
    tags = b"OpusTags" + struct.pack("<I", len(vendor)) + vendor + struct.pack("<I", 0)
    out = [_page(0x02, 0, 0, [head]), _page(0, 0, 1, [tags])]
    seq, per_page = 2, 25
    for i in range(0, len(packets), per_page):
        group = packets[i : i + per_page]
        last = i + per_page >= len(packets)
        out.append(_page(0x04 if last else 0, PRE_SKIP + (i + len(group)) * FRAME_GRANULES, seq, group))
        seq += 1
    return b"".join(out)


def to_pcm(data: bytes) -> bytes:
    """Decodes the stick's framed packets to 16 kHz mono 16-bit PCM. Raises if ffmpeg fails."""
    packets = split_packets(data)
    if not packets:
        return b""
    cmd = ["ffmpeg", "-v", "error", "-f", "ogg", "-i", "-", "-f", "s16le", "-ar", "16000", "-ac", "1", "-"]
    return subprocess.run(cmd, input=wrap(packets), check=True, stdout=subprocess.PIPE, timeout=600).stdout
