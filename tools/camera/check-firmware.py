#!/usr/bin/env python3
"""Check the stock SM-G9209 camera inputs and every generated wire program."""

import argparse
import hashlib
from pathlib import Path
import struct
import zlib

EXPECTED = {
    "s5k4e6-evt1-1304x980.bin": "c7591ec4b1999e5da372cb0d5589857697266b61a54cc09ed0f2fe52863a9b82",
    "s5k4e6-evt1-2608x1960.bin": "502dcfce9d1fa75c4c7307e679c8049589964e2383b0b6aed822d529878f5e56",
    "s5k2p2-f0-2664x1500.bin": "92af1fe137e39536c96a895ceb28d7208de88d1888112443ba2756ab042e790a",
    "s5k2p2-f0-5328x3000.bin": "36339005c735e666885cea1b03ea5cf5b8f6a9e5c48787d0097cee5127893cc0",
    "companion_fw_2p2_evt1.bin": "80196df3922dc337f25407bdfc4aa1688f410e404b20afb2e8255079e2e7726f",
}
REAR_MODES = {
    0: (5328, 3000, 5880, 3168, 0xF82A283F),
    6: (2664, 1500, 5880, 1586, 0xF68EAFA4),
}


def check_program(data, rear):
    if not data.startswith(b"S2P2\x01" if rear else b"S4E6\x01"):
        raise ValueError("invalid wire program header")
    offset = 6 if rear else 5
    length_size = 2 if rear else 1
    count = 0
    timing = {}
    while offset < len(data):
        length = int.from_bytes(data[offset:offset + length_size], "big")
        offset += length_size
        payload = data[offset:offset + length]
        if len(payload) != length or not 3 <= length <= (266 if rear else 255):
            raise ValueError(f"invalid message at byte {offset}")
        address = int.from_bytes(payload[:2], "big")
        if address == 0x0100:
            raise ValueError("stream control must remain in the driver")
        if address == 0x0340 and length == 18:
            for i, value in enumerate(struct.unpack(">8H", payload[2:])):
                timing[address + i * 2] = value
        elif length == 4:
            timing[address] = int.from_bytes(payload[2:], "big")
        count += 1
        offset += length
    if not count or offset != len(data):
        raise ValueError("truncated or empty program")
    if rear:
        target = REAR_MODES.get(data[5])
        values = tuple(timing.get(reg) for reg in (0x034C, 0x034E, 0x0342, 0x0340))
        if not target or values != target[:4] or zlib.crc32(data) != target[4]:
            raise ValueError("unexpected mode, timing or driver CRC")
    return count


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    for name, digest in EXPECTED.items():
        try:
            data = (args.directory / name).read_bytes()
            if hashlib.sha256(data).hexdigest() != digest:
                raise ValueError("SHA-256 mismatch")
            if name.startswith("companion_"):
                footer = int.from_bytes(data[-4:], "little")
                if len(data) != 200112 or zlib.crc32(data[:-4]) != footer or footer != 0x1C5E8D18:
                    raise ValueError("invalid C2 firmware CRC or size")
                print(f"{name} verified, CRC32 {footer:08x}")
            else:
                count = check_program(data, name.startswith("s5k2p2-"))
                print(f"{name} verified, {count} I2C messages")
        except (OSError, ValueError) as err:
            parser.exit(1, f"{name} failed verification ({err})\n")


if __name__ == "__main__":
    main()
