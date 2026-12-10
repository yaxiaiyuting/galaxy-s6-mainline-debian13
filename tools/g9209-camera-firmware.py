#!/usr/bin/env python3
"""Extract S5K4E6 EVT1 I2C sequences from the SM-G9209 stock ISP firmware."""

import argparse
import hashlib
import struct
from pathlib import Path

ISP_SHA256 = "4acdec69c0aba561ad7d3d1c08d70b1411485903f81d9a639dad1a697293b26f"
HEADER = b"S4E6\x01"

# BurstModeEvt1 dispatches to 0x832d8 and 0x837a2. Each function alternates
# ordinary {width, register, value} tuples and literal I2C messages.
BURSTS = (
    (0x835A4, 10),
    (0x835B4, 6),
    (0x835C0, 6),
    (0x835B4, 6),
    (0x835C0, 6),
    (0x835C8, 18),
    (0x835DC, 10),
    (0x835DC, 10),
    (0x835E8, 10),
    (0x835F4, 8),
)
MODES = (
    (2608, 1960, 2920, 2040, (
        (0x1F6550, 11), (0x1F65D4, 6), (0x1F661C, 1), (0x1F6628, 3),
        (0x1F664C, 1), (0x1F6658, 5), (0x1F6694, 1), (0x1F66A0, 1),
        (0x1F66AC, 1), (0x1F66B8, 1), (0x1F66C4, 56),
    )),
    (1304, 980, 5650, 1060, (
        (0x1F6964, 11), (0x1F69E8, 4), (0x1F6A18, 1), (0x1F6A24, 3),
        (0x1F6A48, 1), (0x1F6A54, 5), (0x1F6A90, 1), (0x1F6A9C, 1),
        (0x1F6AA8, 1), (0x1F6AB4, 1), (0x1F6AC0, 58),
    )),
)


def extract_mode(isp, mode):
    width, height, hts, vts, tables = mode
    registers = {}
    sequence = bytearray(HEADER)
    for index, (offset, count) in enumerate(tables):
        for row in range(count):
            size, reg, value = struct.unpack_from("<III", isp, offset + row * 12)
            if size not in (1, 2) or reg > 0xFFFF or value >= 1 << (8 * size):
                raise ValueError(f"invalid register tuple at {offset + row * 12:#x}")
            payload = reg.to_bytes(2, "big") + value.to_bytes(size, "big")
            sequence.append(len(payload))
            sequence.extend(payload)
            registers[reg] = value

        if index < len(BURSTS):
            offset, size = BURSTS[index]
            payload = isp[offset:offset + size]
            if len(payload) != size or not payload.startswith(b"\x6f\x12"):
                raise ValueError(f"invalid I2C burst at {offset:#x}")
            sequence.append(size)
            sequence.extend(payload)

    timing = tuple(registers.get(reg) for reg in (0x034C, 0x034E, 0x0342, 0x0340))
    if timing != (width, height, hts, vts):
        raise ValueError(f"unexpected {width}x{height} sensor timing: {timing}")

    return f"s5k4e6-evt1-{width}x{height}.bin", sequence


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("isp", type=Path, help="stock fimc_is_fw2_2p2.bin")
    parser.add_argument("output", type=Path, help="destination for samsung/ firmware")
    args = parser.parse_args()

    try:
        isp = args.isp.read_bytes()
        if hashlib.sha256(isp).hexdigest() != ISP_SHA256:
            raise ValueError("unexpected ISP firmware SHA-256")
        modes = [extract_mode(isp, mode) for mode in MODES]
        args.output.mkdir(parents=True, exist_ok=True)
        for name, sequence in modes:
            (args.output / name).write_bytes(sequence)
    except (OSError, ValueError, struct.error) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
