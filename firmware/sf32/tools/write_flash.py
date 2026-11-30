#!/usr/bin/env python3
"""Write a file at a NOR offset on a VoiceStick already in USB loader mode."""
import argparse
import json
import struct
import time
import zlib
from pathlib import Path

import serial

SECTOR = 4096
FLASH_SIZE = 8 * 1024 * 1024


def open_port(port):
    return serial.Serial(port, 115200, timeout=3, write_timeout=3, exclusive=True)


def read_sector(port, offset):
    data = bytearray()
    while len(data) < SECTOR:
        count = min(508, SECTOR - len(data))
        with open_port(port) as dev:
            dev.write(b"READ" + struct.pack("<II", offset + len(data), count))
            if dev.read(4) != b"DATA":
                raise RuntimeError("Loader rejected flash read")
            chunk = dev.read(count)
            if len(chunk) != count:
                raise RuntimeError("Incomplete flash read")
            data.extend(chunk)
    return data


def write_sector(port, offset, data):
    if len(data) != SECTOR or offset % SECTOR:
        raise ValueError("Expected one aligned sector")
    with open_port(port) as dev:
        dev.write(b"WRIT" + struct.pack("<II", offset, zlib.crc32(data)))
        if dev.read(4) != b"PLAN" or dev.read(8) != struct.pack("<II", offset, SECTOR):
            raise RuntimeError("Loader rejected erase range")
        dev.write(data)
        if dev.read(4) != b"RCVD":
            raise RuntimeError("Loader did not acknowledge the complete sector")
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        with open_port(port) as dev:
            dev.write(b"WSTA")
            status = dev.read(4)
        if status == b"DONE":
            if read_sector(port, offset) != data:
                raise RuntimeError("Sector readback mismatch")
            return
        if status != b"BUSY":
            raise RuntimeError(f"Sector write failed: {status!r}")
        time.sleep(.05)
    raise RuntimeError("Sector write timed out")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True)
    parser.add_argument("offset", type=lambda value: int(value, 0))
    parser.add_argument("file", type=Path)
    args = parser.parse_args()
    size = args.file.stat().st_size
    end = args.offset + size
    if not size or args.offset < 0 or end > FLASH_SIZE:
        parser.error("File must fit inside the 8 MiB NOR window")
    with open_port(args.port) as dev:
        dev.write(b"HELP")
        info = json.loads(dev.readline())
    if info.get("mode") != "loader" or "WRIT" not in info.get("commands", {}):
        parser.error("Select a VoiceStick loader with WRIT support")
    start = args.offset // SECTOR * SECTOR
    print(f"Sector range [0x{start:x}, 0x{(end + SECTOR - 1) // SECTOR * SECTOR:x})", flush=True)
    with args.file.open("rb") as src:
        for offset in range(start, end, SECTOR):
            sector = read_sector(args.port, offset)
            lo = max(0, args.offset - offset)
            hi = min(SECTOR, end - offset)
            chunk = src.read(hi - lo)
            if len(chunk) != hi - lo:
                raise RuntimeError("Input file changed during transfer")
            if sector[lo:hi] != chunk:
                sector[lo:hi] = chunk
                write_sector(args.port, offset, sector)
            print(f"Verified offset 0x{offset:x}", flush=True)


if __name__ == "__main__":
    main()
