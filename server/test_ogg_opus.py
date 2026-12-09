"""Tests ogg_opus.py against real Opus: ffmpeg encodes a recording the way the stick would (16 kHz mono, 20 ms
frames, VOIP, 24 kbit/s), the packets are pulled out and framed as the stick frames them, and ogg_opus must
turn them back into audio that matches what ffmpeg itself decodes.

Run: python3 server/test_ogg_opus.py   (needs ffmpeg with libopus)
"""
import math
import struct
import subprocess
import unittest

import ogg_opus

RATE = 16000


def speechlike(seconds: float) -> bytes:
    """A wobbling tone with some noise, 16 kHz 16-bit mono. Not speech, but it makes the encoder work."""
    n = int(RATE * seconds)
    out = bytearray()
    seed = 12345
    for i in range(n):
        seed = (seed * 1103515245 + 12345) & 0x7FFFFFFF
        noise = (seed >> 16) % 400 - 200
        tone = 6000 * math.sin(i * 0.07 + 3 * math.sin(i * 0.0004)) * (0.6 + 0.4 * math.sin(i * 0.0011))
        out += struct.pack("<h", int(tone) + noise)
    return bytes(out)


def ffmpeg(args: list, data: bytes) -> bytes:
    return subprocess.run(["ffmpeg", "-v", "error"] + args, input=data, check=True, stdout=subprocess.PIPE).stdout


def read_ogg_packets(ogg: bytes) -> list:
    """A minimal Ogg demuxer, just enough to get the audio packets out of ffmpeg's file."""
    packets, at, partial, page_no = [], 0, b"", 0
    while at < len(ogg):
        assert ogg[at : at + 4] == b"OggS"
        nseg = ogg[at + 26]
        lacing = ogg[at + 27 : at + 27 + nseg]
        at += 27 + nseg
        for lace in lacing:
            partial += ogg[at : at + lace]
            at += lace
            if lace < 255:
                if page_no >= 2:  # pages 0 and 1 are OpusHead and OpusTags
                    packets.append(partial)
                partial = b""
        page_no += 1
    return packets


class OggOpusTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.pcm = speechlike(10)
        encoded = ffmpeg(
            ["-f", "s16le", "-ar", "16000", "-ac", "1", "-i", "-", "-c:a", "libopus", "-b:a", "24k",
             "-application", "voip", "-frame_duration", "20", "-f", "ogg", "-"], cls.pcm)
        cls.packets = read_ogg_packets(encoded)
        cls.framed = b"".join(struct.pack("<H", len(p)) + p for p in cls.packets)
        cls.reference = ffmpeg(["-f", "ogg", "-i", "-", "-f", "s16le", "-ar", "16000", "-ac", "1", "-"], encoded)

    def test_packets_are_20_ms_frames(self):
        self.assertEqual(len(self.packets), 501)  # 500 for the audio, one more that ffmpeg adds to flush the encoder
        self.assertLess(sum(map(len, self.packets)) * 8 / 10 / 1000, 30)  # about 24 kbit/s

    def test_split_packets_undoes_the_framing(self):
        self.assertEqual(ogg_opus.split_packets(self.framed), self.packets)

    def test_split_packets_stops_at_a_cut_packet(self):
        self.assertEqual(ogg_opus.split_packets(self.framed[:-5]), self.packets[:-1])
        self.assertEqual(ogg_opus.split_packets(b"\x00"), [])
        self.assertEqual(ogg_opus.split_packets(b""), [])

    def test_decoded_audio_matches_the_reference_decode(self):
        decoded = ogg_opus.to_pcm(self.framed)
        # ffmpeg's own file says exactly where the audio ends; ours ends at the last whole 20 ms frame.
        self.assertLess(abs(len(decoded) - len(self.reference)), 2 * 320 * 2)
        n = min(len(decoded), len(self.reference)) // 2
        ours, theirs = struct.unpack(f"<{n}h", decoded[: 2 * n]), struct.unpack(f"<{n}h", self.reference[: 2 * n])
        off = [abs(a - b) for a, b in zip(ours, theirs)]
        # The same decoder, so the samples match; a few differ slightly where the resampler ends the file.
        self.assertLess(sum(1 for d in off if d), n * 0.001)
        self.assertLess(max(off), 64)

    def test_decoded_audio_has_the_length_of_what_was_recorded(self):
        decoded = ogg_opus.to_pcm(self.framed)
        self.assertAlmostEqual(len(decoded) / 2 / RATE, 10.0, delta=0.05)  # within one frame

    def test_a_long_recording_with_a_partial_last_page(self):
        packets = self.packets[:77]  # not a multiple of 25 per page
        decoded = ogg_opus.to_pcm(b"".join(struct.pack("<H", len(p)) + p for p in packets))
        self.assertAlmostEqual(len(decoded) / 2 / RATE, 77 * 0.02, delta=0.05)

    def test_nothing_in_nothing_out(self):
        self.assertEqual(ogg_opus.to_pcm(b""), b"")

    def test_crc_of_a_known_page(self):
        # ffmpeg's own header page must get the CRC that ogg_opus computes for the same bytes.
        encoded = ffmpeg(["-f", "s16le", "-ar", "16000", "-ac", "1", "-i", "-", "-c:a", "libopus", "-f", "ogg", "-"],
                         self.pcm[:3200])
        end = 27 + encoded[26] + sum(encoded[27 : 27 + encoded[26]])
        page = bytearray(encoded[:end])
        (stored,) = struct.unpack_from("<I", page, 22)
        page[22:26] = b"\0\0\0\0"
        self.assertEqual(ogg_opus._crc(bytes(page)), stored)


if __name__ == "__main__":
    unittest.main()
