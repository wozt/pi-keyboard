import unittest

import sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "common" / "protocol" / "python"))

from pk_protocol import (
    RxParser, cobs_decode, cobs_encode, decode_frame, decode_message,
    encode_frame, encode_message, MSG_PING,
)


class PythonProtocolTests(unittest.TestCase):
    def test_cobs_roundtrip_with_zero_and_boundaries(self):
        vectors = [
            b"\x00",
            b"\x01\x02\x00\x03",
            bytes(range(1, 255)),
            bytes(range(1, 255)) + b"\x00" + b"abc",
            b"\xff" * 300,
        ]
        for plain in vectors:
            encoded = cobs_encode(plain)
            self.assertNotIn(0, encoded[:-1])
            self.assertEqual(encoded[-1], 0)
            self.assertEqual(cobs_decode(encoded[:-1]), plain)

    def test_frame_roundtrip(self):
        payload = bytes(range(32))
        plain = encode_frame(MSG_PING, 0x1234, payload)
        frame = decode_frame(plain)
        self.assertEqual(frame.msg_type, MSG_PING)
        self.assertEqual(frame.sequence, 0x1234)
        self.assertEqual(frame.payload, payload)

    def test_message_roundtrip(self):
        payload = b"abc\x00def"
        wire = encode_message(MSG_PING, 7, payload)
        frame = decode_message(wire)
        self.assertEqual(frame.payload, payload)

    def test_crc_error_rejected(self):
        plain = bytearray(encode_frame(MSG_PING, 1, b"x"))
        plain[-1] ^= 1
        with self.assertRaises(ValueError):
            decode_frame(bytes(plain))

    def test_parser_accepts_split_frames(self):
        wire = encode_message(MSG_PING, 9, b"split") + encode_message(MSG_PING, 10, b"frames")
        parser = RxParser()
        frames = []
        for byte in wire:
            frames.extend(parser.push(bytes([byte])))
        self.assertEqual(len(frames), 2)
        self.assertEqual(frames[0].payload, b"split")
        self.assertEqual(frames[1].payload, b"frames")
        self.assertEqual(parser.rx_frames, 2)
        self.assertEqual(parser.rx_errors, 0)


if __name__ == "__main__":
    unittest.main()
