"""Python implementation of the pi-keyboard UART protocol."""
from __future__ import annotations

import zlib
from dataclasses import dataclass

PROTOCOL_MAJOR = 1
PROTOCOL_MINOR = 0
MAGIC = b"PK"
HEADER_SIZE = 8
CRC_SIZE = 4
MAX_PAYLOAD = 1056
MAX_FRAME_SIZE = HEADER_SIZE + MAX_PAYLOAD + CRC_SIZE
MAX_ENCODED_SIZE = MAX_FRAME_SIZE + MAX_FRAME_SIZE // 254 + 2

MSG_HELLO = 0x01
MSG_GET_VERSION = 0x02
MSG_GET_CAPABILITIES = 0x03
MSG_PING = 0x04
MSG_PONG = 0x05
MSG_GET_STATUS = 0x06
MSG_GET_STATS = 0x07
MSG_RESET_STATS = 0x08
MSG_HID_REPORT = 0x09
MSG_ENTER_UPDATE = 0x0A
MSG_SET_BAUD = 0x0B
MSG_REBOOT = 0x0C
MSG_WATCHDOG_TEST = 0x0D
MSG_HID_CONSUMER = 0x0E
MSG_HID_ACK_CTRL = 0x0F
MSG_HID_COMPLETE = 0x10
MSG_BOOT_OK = 0x11
MSG_UPDATE_BEGIN = 0x20
MSG_UPDATE_CHUNK = 0x21
MSG_UPDATE_END = 0x22
MSG_UPDATE_STATUS = 0x23
MSG_ACK = 0x7E
MSG_NACK = 0x7F

ERR_NAMES = {
    0: "none",
    1: "short",
    2: "bad_magic",
    3: "bad_version",
    4: "bad_length",
    5: "bad_crc",
    6: "bad_cobs",
}


def crc32(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def cobs_encode(data: bytes) -> bytes:
    if not data:
        raise ValueError("empty COBS input")
    out = bytearray()
    block = bytearray()
    for byte in data:
        if byte == 0:
            out.append(len(block) + 1)
            out.extend(block)
            block.clear()
        else:
            block.append(byte)
            if len(block) == 254:
                out.append(255)
                out.extend(block)
                block.clear()
    out.append(len(block) + 1)
    out.extend(block)
    out.append(0)
    return bytes(out)


def cobs_decode(data: bytes) -> bytes:
    if not data:
        raise ValueError("empty COBS frame")
    out = bytearray()
    index = 0
    while index < len(data):
        code = data[index]
        index += 1
        if code == 0 or index + code - 1 > len(data):
            raise ValueError("invalid COBS code")
        chunk = data[index:index + code - 1]
        if 0 in chunk:
            raise ValueError("zero inside COBS frame")
        out.extend(chunk)
        index += code - 1
        if code != 0xFF and index < len(data):
            out.append(0)
    return bytes(out)


def encode_frame(msg_type: int, sequence: int, payload: bytes = b"") -> bytes:
    if len(payload) > MAX_PAYLOAD:
        raise ValueError("payload too large")
    header = bytearray(MAGIC)
    header.extend((PROTOCOL_MAJOR, msg_type & 0xFF))
    header.extend((sequence & 0xFFFF).to_bytes(2, "little"))
    header.extend((len(payload)).to_bytes(2, "little"))
    plain = bytes(header) + payload
    return plain + crc32(plain).to_bytes(4, "little")


@dataclass
class Frame:
    msg_type: int
    sequence: int
    payload: bytes
    protocol_major: int = PROTOCOL_MAJOR


def decode_frame(data: bytes) -> Frame:
    if len(data) < HEADER_SIZE + CRC_SIZE:
        raise ValueError("short frame")
    if data[:2] != MAGIC:
        raise ValueError("bad magic")
    if data[2] != PROTOCOL_MAJOR:
        raise ValueError("unsupported protocol version")
    payload_len = int.from_bytes(data[6:8], "little")
    if payload_len > MAX_PAYLOAD or len(data) != HEADER_SIZE + payload_len + CRC_SIZE:
        raise ValueError("bad length")
    expected = int.from_bytes(data[-4:], "little")
    actual = crc32(data[:-4])
    if expected != actual:
        raise ValueError("bad crc")
    return Frame(data[3], int.from_bytes(data[4:6], "little"), data[8:-4], data[2])


def encode_message(msg_type: int, sequence: int, payload: bytes = b"") -> bytes:
    return cobs_encode(encode_frame(msg_type, sequence, payload))


def decode_message(data: bytes) -> Frame:
    if data.endswith(b"\0"):
        data = data[:-1]
    return decode_frame(cobs_decode(data))


class RxParser:
    def __init__(self):
        self.buffer = bytearray()
        self.rx_frames = 0
        self.rx_errors = 0

    def push(self, data: bytes) -> list[Frame]:
        frames: list[Frame] = []
        for byte in data:
            if byte == 0:
                if self.buffer:
                    try:
                        frames.append(decode_frame(cobs_decode(bytes(self.buffer))))
                        self.rx_frames += 1
                    except ValueError:
                        self.rx_errors += 1
                    self.buffer.clear()
            else:
                self.buffer.append(byte)
                if len(self.buffer) > MAX_ENCODED_SIZE:
                    self.rx_errors += 1
                    self.buffer.clear()
        return frames
