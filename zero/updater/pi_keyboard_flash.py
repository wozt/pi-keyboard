#!/usr/bin/env python3
from __future__ import annotations

import argparse
import hashlib
import os
import serial
import struct
import sys
import re
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "common" / "protocol" / "python"))
from pk_protocol import (
    Frame, RxParser, MSG_ACK, MSG_NACK, MSG_HELLO, MSG_GET_VERSION,
    MSG_GET_CAPABILITIES, MSG_PING, MSG_PONG, MSG_GET_STATUS, MSG_GET_STATS,
    MSG_ENTER_UPDATE, MSG_SET_BAUD, MSG_UPDATE_BEGIN, MSG_UPDATE_CHUNK,
    MSG_UPDATE_END, MSG_REBOOT, MSG_WATCHDOG_TEST, encode_message,
)

VALID_BAUDS = (115200, 460800, 921600, 1000000, 2000000)
MAX_IMAGE_SIZE = 1536 * 1024
CHUNK_SIZE = 1024


class ProtocolError(RuntimeError):
    pass


class PicoUart:
    def __init__(self, port: str, baud: int, timeout: float = 0.02):
        self.port_name = port
        self.baud = baud
        self.ser = serial.Serial(port, baudrate=baud, bytesize=8, parity="N", stopbits=1,
                                 timeout=timeout, write_timeout=2, exclusive=True)
        self.parser = RxParser()
        self.sequence = 1
        self.ser.reset_input_buffer()
        self.ser.reset_output_buffer()

    def close(self) -> None:
        self.ser.close()

    def set_baud(self, baud: int) -> None:
        self.ser.baudrate = baud
        self.baud = baud

    def send(self, msg_type: int, payload: bytes = b"", sequence: int | None = None) -> int:
        seq = self.sequence if sequence is None else sequence
        if sequence is None:
            self.sequence = (self.sequence + 1) & 0xFFFF
            if self.sequence == 0:
                self.sequence = 1
        self.ser.write(encode_message(msg_type, seq, payload))
        self.ser.flush()
        return seq

    def read_frames(self, duration: float = 0.2) -> list[Frame]:
        end = time.monotonic() + duration
        frames: list[Frame] = []
        while time.monotonic() < end:
            data = self.ser.read(512)
            if data:
                frames.extend(self.parser.push(data))
        return frames

    def request(self, msg_type: int, payload: bytes = b"", response_types: set[int] | None = None,
                timeout: float = 1.5) -> Frame:
        seq = self.send(msg_type, payload)
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            for frame in self.read_frames(0.02):
                if frame.sequence != seq:
                    continue
                if frame.msg_type == MSG_NACK:
                    reason = frame.payload[0] if frame.payload else 255
                    raise ProtocolError(f"NACK reason={reason}")
                if response_types is None or frame.msg_type in response_types:
                    return frame
        raise TimeoutError(f"timeout waiting for response to type 0x{msg_type:02x}")

    def ack(self, msg_type: int, payload: bytes = b"", timeout: float = 1.5) -> None:
        frame = self.request(msg_type, payload, {MSG_ACK}, timeout)
        if frame.payload and frame.payload[0] != 0:
            raise ProtocolError(f"ACK status={frame.payload[0]}")

    def ping(self) -> float:
        marker = os.urandom(8)
        start = time.monotonic()
        frame = self.request(MSG_PING, marker, {MSG_PONG}, 1.0)
        if frame.payload != marker:
            raise ProtocolError("PONG payload mismatch")
        return time.monotonic() - start


def parse_version(payload: bytes) -> dict:
    if len(payload) < 48:
        return {"raw": payload.hex()}
    return {
        "role": {1: "bootloader", 2: "application"}.get(payload[0], f"unknown-{payload[0]}"),
        "protocol": f"{payload[1]}.{payload[2]}",
        "active_partition": None if payload[3] == 0xFF else payload[3],
        "uptime_ms": struct.unpack_from("<I", payload, 4)[0],
        "baud": struct.unpack_from("<I", payload, 8)[0],
        "version": payload[12:48].split(b"\0", 1)[0].decode("ascii", "replace"),
    }


def parse_status(payload: bytes) -> dict:
    if len(payload) < 24:
        return {"raw": payload.hex()}
    return {
        "flags": list(payload[:4]),
        "uptime_ms": struct.unpack_from("<I", payload, 4)[0],
        "baud": struct.unpack_from("<I", payload, 8)[0],
        "counters": list(struct.unpack_from("<III", payload, 12)),
    }


def verify_image(path: Path) -> tuple[bytes, str]:
    data = path.read_bytes()
    if len(data) < 256:
        raise ProtocolError("image too small")
    if len(data) > MAX_IMAGE_SIZE:
        raise ProtocolError(f"image too large: {len(data)} > {MAX_IMAGE_SIZE}")
    sp, reset = struct.unpack_from("<II", data, 0)
    if sp < 0x20000000 or sp > 0x20082000 or (sp & 3):
        raise ProtocolError(f"invalid initial stack pointer 0x{sp:08x}")
    if (reset & 0xFF000001) != 0x10000001:
        raise ProtocolError(f"invalid reset vector 0x{reset:08x}")
    marker = bytes.fromhex("d3deffff")
    if marker not in data[:1024]:
        raise ProtocolError("RP2350 IMAGE_DEF block marker not found in first KiB")
    return data, hashlib.sha256(data).hexdigest()


def get_version(uart: PicoUart, quiet: bool = False) -> dict:
    try:
        frame = uart.request(MSG_GET_VERSION, b"", {MSG_GET_VERSION}, 0.8)
        return parse_version(frame.payload)
    except (TimeoutError, ProtocolError) as exc:
        if quiet:
            return {}
        raise exc


def enter_bootloader(uart: PicoUart) -> dict:
    enter_started = time.monotonic()
    version = get_version(uart, quiet=True)
    if version.get("role") == "bootloader":
        return version
    if version.get("role") == "application":
        uart.ack(MSG_ENTER_UPDATE, timeout=1.0)
        time.sleep(1.0)
    deadline = time.monotonic() + 5.0
    while time.monotonic() < deadline:
        try:
            seq = uart.send(MSG_ENTER_UPDATE)
        except serial.SerialException:
            time.sleep(0.05)
            continue
        for frame in uart.read_frames(0.25):
            if (frame.msg_type == MSG_ACK and frame.sequence == seq
                    and time.monotonic() - enter_started >= 1.0):
                return {"role": "bootloader", "version": "present", "protocol": "1.0"}
        try:
            version = get_version(uart, quiet=True)
            if version.get("role") == "bootloader":
                return version
        except Exception:
            pass
        time.sleep(0.05)
    raise TimeoutError("Pico did not enter bootloader update mode")


def update_firmware(args: argparse.Namespace) -> int:
    image_path = Path(args.firmware).resolve()
    data, digest = verify_image(image_path)
    version_match = re.search(rb"PI-KEYBOARD 0001-[A-Z]", data)
    expected_version = version_match.group(0).decode("ascii") if version_match else None
    print(f"image={image_path} size={len(data)} sha256={digest} expected_version={expected_version}")
    uart = PicoUart(args.port, args.baud)
    try:
        version = enter_bootloader(uart)
        print(f"bootloader: {version.get('version')} protocol={version.get('protocol')}")
        time.sleep(0.8)
        uart.ack(MSG_ENTER_UPDATE, timeout=2.0)
        print("bootloader update mode confirmed")
        uart.ack(MSG_UPDATE_BEGIN, struct.pack("<I", len(data)) + bytes.fromhex(digest), timeout=15.0)
        print("update begin accepted; target partition erased")
        started = time.monotonic()
        padded_len = (len(data) + 255) & ~255
        offset = 0
        last_percent = -1
        while offset < padded_len:
            chunk = data[offset:offset + CHUNK_SIZE]
            if len(chunk) < CHUNK_SIZE:
                chunk += bytes(CHUNK_SIZE - len(chunk))
            if len(chunk) % 256:
                chunk += bytes(256 - (len(chunk) % 256))
            uart.ack(MSG_UPDATE_CHUNK, struct.pack("<I", offset) + chunk, timeout=4.0)
            offset += len(chunk)
            percent = min(100, int(offset * 100 / padded_len))
            if percent != last_percent:
                print(f"\rprogress {percent:3d}% ({min(offset, len(data))}/{len(data)} bytes)", end="", flush=True)
                last_percent = percent
        print()
        uart.ack(MSG_UPDATE_END, timeout=3.0)
        elapsed = time.monotonic() - started
        print(f"transfer finished in {elapsed:.2f}s; waiting for application reboot")
        time.sleep(1.8)
        uart.ser.reset_input_buffer()
        final = get_version(uart, quiet=True)
        if not final:
            deadline = time.monotonic() + 4
            while time.monotonic() < deadline and not final:
                final = get_version(uart, quiet=True)
                time.sleep(0.1)
        print("final version:", final or "no UART response")
        if final.get("role") != "application":
            raise ProtocolError("device did not reboot into application")
        if expected_version and final.get("version") != expected_version:
            raise ProtocolError(f"version mismatch after update: expected {expected_version!r}, got {final.get('version')!r}")
        print("UART firmware update verified")
        return 0
    finally:
        uart.close()


def command_info(args: argparse.Namespace) -> int:
    uart = PicoUart(args.port, args.baud)
    try:
        hello = uart.request(MSG_HELLO, b"", {MSG_HELLO}, 1.0)
        version = parse_version(uart.request(MSG_GET_VERSION, b"", {MSG_GET_VERSION}, 1.0).payload)
        caps = uart.request(MSG_GET_CAPABILITIES, b"", {MSG_GET_CAPABILITIES}, 1.0).payload
        print("hello:", hello.payload.decode("ascii", "replace"))
        print("version:", version)
        print("capabilities:", caps.hex())
        try:
            print("ping_rtt_ms:", round(uart.ping() * 1000, 3))
        except Exception as exc:
            print("ping failed:", exc)
        return 0
    finally:
        uart.close()


def command_status(args: argparse.Namespace) -> int:
    uart = PicoUart(args.port, args.baud)
    try:
        version = parse_version(uart.request(MSG_GET_VERSION, b"", {MSG_GET_VERSION}, 1.0).payload)
        status = parse_status(uart.request(MSG_GET_STATUS, b"", {MSG_GET_STATUS}, 1.0).payload)
        stats = uart.request(MSG_GET_STATS, b"", {MSG_GET_STATS}, 1.0).payload
        print("version:", version)
        print("status:", status)
        print("stats:", stats.hex())
        return 0
    finally:
        uart.close()


def command_verify(args: argparse.Namespace) -> int:
    data, digest = verify_image(Path(args.firmware))
    print(f"valid image candidate: size={len(data)} sha256={digest}")
    return 0


def command_set_baud(args: argparse.Namespace) -> int:
    if args.new_baud not in VALID_BAUDS:
        raise ProtocolError("unsupported baud rate")
    uart = PicoUart(args.port, args.baud)
    try:
        uart.ack(MSG_SET_BAUD, struct.pack("<I", args.new_baud), timeout=1.0)
        time.sleep(0.08)
        uart.set_baud(args.new_baud)
        rtt = uart.ping()
        print(f"baud {args.new_baud} active, ping_rtt_ms={rtt * 1000:.3f}")
        return 0
    finally:
        uart.close()


def command_reboot(args: argparse.Namespace) -> int:
    uart = PicoUart(args.port, args.baud)
    try:
        uart.ack(MSG_REBOOT, timeout=1.0)
    finally:
        uart.close()
    time.sleep(2.0)
    uart = PicoUart(args.port, args.baud)
    try:
        version = get_version(uart)
        print("version after normal reboot:", version)
        if version.get("role") != "application":
            raise ProtocolError("device did not return to application after normal reboot")
        return 0
    finally:
        uart.close()


def command_watchdog_test(args: argparse.Namespace) -> int:
    uart = PicoUart(args.port, args.baud)
    try:
        uart.ack(MSG_WATCHDOG_TEST, timeout=1.0)
    finally:
        uart.close()
    time.sleep(4.0)
    uart = PicoUart(args.port, args.baud)
    try:
        version = get_version(uart)
        print("version after watchdog reset:", version)
        if version.get("role") != "bootloader":
            raise ProtocolError("watchdog reset did not reach bootloader")
        uart.ack(MSG_REBOOT, timeout=1.0)
    finally:
        uart.close()
    time.sleep(2.0)
    uart = PicoUart(args.port, args.baud)
    try:
        version = get_version(uart)
        print("version after recovery reboot:", version)
        if version.get("role") != "application":
            raise ProtocolError("device did not recover to application")
        print("watchdog recovery verified")
        return 0
    finally:
        uart.close()


def main() -> int:
    parser = argparse.ArgumentParser(prog="pi-keyboard-flash")
    parser.add_argument("--port", default="/dev/serial0")
    parser.add_argument("--baud", type=int, default=115200, choices=VALID_BAUDS)
    sub = parser.add_subparsers(dest="command", required=True)
    sub.add_parser("info")
    sub.add_parser("status")
    verify = sub.add_parser("verify")
    verify.add_argument("firmware")
    update = sub.add_parser("update")
    update.add_argument("firmware")
    sub.add_parser("reboot")
    sub.add_parser("watchdog-test")
    baud = sub.add_parser("set-baud")
    baud.add_argument("new_baud", type=int)
    args = parser.parse_args()
    try:
        if args.command == "info":
            return command_info(args)
        if args.command == "status":
            return command_status(args)
        if args.command == "verify":
            return command_verify(args)
        if args.command == "update":
            return update_firmware(args)
        if args.command == "reboot":
            return command_reboot(args)
        if args.command == "watchdog-test":
            return command_watchdog_test(args)
        if args.command == "set-baud":
            return command_set_baud(args)
        return 2
    except (serial.SerialException, TimeoutError, ProtocolError, OSError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
