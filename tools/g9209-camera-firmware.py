#!/usr/bin/env python3
"""Extract camera register data from the SM-G9209 stock ISP firmware."""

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


def register_rows(isp, offset, count):
    for row in range(count):
        address = offset + row * 12
        size, reg, value = struct.unpack_from("<III", isp, address)
        if size not in (1, 2) or reg > 0xFFFF or value >= 1 << (8 * size):
            raise ValueError(f"invalid register tuple at {address:#x}")
        yield size, reg, value


def extract_front_mode(isp, mode):
    width, height, hts, vts, tables = mode
    registers = {}
    sequence = bytearray(HEADER)
    for index, (offset, count) in enumerate(tables):
        for size, reg, value in register_rows(isp, offset, count):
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


# The diagnostic string for sensor ID 0x2102 / 0xf0 is "Rev. 3", but
# GetEVTVer (0x7b41e) sets selector 4, not 3 (0xc7). It uses BurstMode
# at 0x7baf4 and the 0x276400 table. Counts here are rows, not words.
REAR_MODES = {
    0: (5328, 3000, 5880, 3168, 0x1C8504, 0x1C8570),
    6: (2664, 1500, 5880, 1586, 0x1C9594, 0x1C95F4),
}


def extract_rear_mode(isp, mode):
    """Build big-endian length-prefixed I2C messages for a cold start."""
    width, height, hts, vts, setup, timing = REAR_MODES[mode]
    sequence = bytearray(b"S2P2\x01" + bytes([mode]))

    def message(payload):
        sequence.extend(struct.pack(">H", len(payload)))
        sequence.extend(payload)

    def write(reg, value, size=2):
        message(struct.pack(">H", reg) + value.to_bytes(size, "big"))

    def table(offset, count):
        for size, reg, value in register_rows(isp, offset, count):
            write(reg, value, size)

    def burst(offset, length, reg):
        data = isp[offset:offset + length]
        if len(data) != length or data[:2] != struct.pack(">H", reg):
            raise ValueError(f"invalid rear I2C burst at {offset:#x}")
        message(data)

    # Reset and settle before this program. No sensor stream-on in the blob.
    write(0x6028, 0x4000)
    write(0x6214, 0x7970)
    write(0x6218, 0x7150)
    write(0x6226, 1)
    write(0x6028, 0x4000)
    write(0x70D4, 1)
    write(0x306C, 0x4000)
    write(0x306A, 0)
    write(0x6028, 0x2000)
    write(0x602A, 0x11D0)
    write(0x6F12, 1, 1)
    write(0x6004, 1)
    write(0x602A, 0x4000)
    burst(0x1C79B4, 266, 0x6F12)
    table(0x1C7AC0, 4)
    table(0x1C7AF0, 215)

    if mode == 6:
        table(0x1C944C, 5)
        burst(0x1C9488, 266, 0x6F12)
    table(setup, 8 if mode == 6 else 9)
    burst(timing, 18, 0x0340)
    burst(timing + 18, 10, 0x0380)
    timing_data = struct.unpack_from(">9H", isp, timing)
    if timing_data[1:3] != (vts, hts) or timing_data[-2:] != (width, height):
        raise ValueError(f"unexpected rear mode {mode} timing")
    table(timing + 28, 43)
    ptr = struct.unpack_from("<I", isp, 0x276400 + mode * 4)[0]
    words = struct.unpack_from("<I", isp, 0x1CAA24 + mode * 4)[0]
    if words != 27:
        raise ValueError(f"unexpected rear mode {mode} suffix")
    table(ptr, words // 3)
    write(0x6028, 0x2000)
    write(0x602A, 0x11D0)
    write(0x6F12, 1, 1)
    write(0x0B0E, 0, 1)
    write(0x6028, 0x4000)
    return f"s5k2p2-f0-{width}x{height}.bin", sequence


def extract_rear_tables(isp):
    """Export legacy selector 3 (0xc7) tables, not the 0xf0 cold-start program."""
    pointers = struct.unpack_from("<9I", isp, 0x276458)
    word_counts = struct.unpack_from("<9I", isp, 0x1CAA7C)
    tables = [("s5k2p2_global", 0x1C44EC, 0x618)]
    tables.extend(
        (f"s5k2p2_mode_{index}", offset, words)
        for index, (offset, words) in enumerate(zip(pointers, word_counts))
    )
    lines = [
        "/* S5K2P2 selector 3 (0xc7) table data extracted from fimc_is_fw2_2p2.bin. */",
        "/* Table rows only. Companion and sensor bring-up have separate sequences. */",
        "struct s5k2p2_reg { unsigned char width; unsigned short reg, value; };",
        "",
    ]
    for name, offset, words in tables:
        if not words or words % 3:
            raise ValueError(f"invalid rear table length at {offset:#x}")
        lines.append(f"static const struct s5k2p2_reg {name}[] = {{")
        for width, reg, value in register_rows(isp, offset, words // 3):
            lines.append(f"\t{{ {width}, 0x{reg:04x}, 0x{value:04x} }},")
        lines.extend(("};", ""))
    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("isp", type=Path, help="stock fimc_is_fw2_2p2.bin")
    parser.add_argument("output", type=Path, help="destination directory")
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--rear", action="store_true",
                       help="extract SM-G9209 S5K2P2 0xf0 cold-start I2C programs")
    group.add_argument("--rear-tables", action="store_true",
                       help="export legacy selector 3 (0xc7) tables for analysis only")
    args = parser.parse_args()

    try:
        isp = args.isp.read_bytes()
        if hashlib.sha256(isp).hexdigest() != ISP_SHA256:
            raise ValueError("unexpected ISP firmware SHA-256")
        if args.rear:
            files = [extract_rear_mode(isp, mode) for mode in REAR_MODES]
        elif args.rear_tables:
            files = [("s5k2p2-rev3-tables.h", extract_rear_tables(isp).encode())]
        else:
            files = [extract_front_mode(isp, mode) for mode in MODES]
        args.output.mkdir(parents=True, exist_ok=True)
        for name, sequence in files:
            (args.output / name).write_bytes(sequence)
    except (OSError, ValueError, struct.error) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
