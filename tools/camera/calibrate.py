#!/usr/bin/env python3
"""Check the Samsung matrices or measure black, Bayer order and neutral gains."""

import argparse
import hashlib
import json
import math
from pathlib import Path
import statistics
import struct

HAL = "d4e72be72488f25f70b4947906358cc1564dbba30760db8e01962230ccfc4885"
BAYER = {"BA10": "GRBG", "RG10": "RGGB", "GB10": "GBRG", "BG10": "BGGR"}
SIZES = {"rear": [[2664, 1500], [5328, 3000]], "front": [[1304, 980], [2608, 1960]]}
XYZ_D50_TO_SRGB = ((3.1338561, -1.6168667, -0.4906146),
                   (-0.9787684, 1.9161415, 0.0334540),
                   (0.0719453, -0.2289914, 1.4052427))


def dot(a, b):
    return sum(x * y for x, y in zip(a, b))


def matrices(path):
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != HAL:
        raise ValueError("unexpected libexynoscamera3.so build")

    def matrix(address):
        # The second ELF LOAD segment maps file 0x1302a0 to VA 0x1402a0.
        pairs = struct.unpack_from("<18i", data, address - 0x10000)
        ratios = [x / y for x, y in zip(pairs[::2], pairs[1::2])]
        return [ratios[i:i + 3] for i in (0, 3, 6)]

    result = {"front": matrix(0x159890)}
    for i, (name, white) in enumerate((("D65", (0.95047, 1.0, 1.08883)),
                                      ("A", (1.09850, 1.0, 0.35585)))):
        colour = matrix(0x158CC0 + 72 * i)
        forward = matrix(0x158D50 + 72 * i)
        red, green, blue = [dot(row, white) for row in colour]
        rows = []
        for row in XYZ_D50_TO_SRGB:
            rgb = [dot(row, column) for column in zip(*forward)]
            rows.append([round(x / sum(rgb), 7) for x in rgb])
        result[name] = {"matrix": rows, "gainR": green / red, "gainB": green / blue,
                        "blueRedRatio": round(red / blue, 7)}
    return result


def read_patch(path, exposure):
    lines = path.read_text().splitlines()
    records = [json.loads(line) for line in lines if line.startswith("{")]
    records = [item for item in records if item.get("exposure") == exposure]
    if len(records) != 1:
        raise ValueError(f"{path} needs one patch at exposure {exposure}")
    item = records[0]
    if item["size"] not in SIZES[item["side"]] or item["format"] not in BAYER or item["gain"] != 32:
        raise ValueError(f"unsupported camera configuration in {path}")
    check_patch(item, path)
    if "flat48" in item:
        # Calibration samples appear before STREAMOFF and the restore step.
        # Refuse interrupted logs even if a complete grid was already printed.
        last = lines[-1].split()
        if (len(last) != 5 or last[:2] != ["Capture", "completed,"] or
                not last[2].isdecimal() or last[3:] != ["sequence", "gaps"]):
            raise ValueError(f"incomplete flat capture in {path}")
        if int(last[2]) and item["size"] != SIZES["rear"][1]:
            raise ValueError(f"unexpected gaps in {path}")
    return item


def check_patch(item, source):
    for key in ("p10", "p50", "p90"):
        if len(item[key]) != 4 or any(type(n) is not int or not 0 <= n <= 1023 for n in item[key]):
            raise ValueError(f"invalid RAW10 quantiles in {source}")
    for low, mid, high in zip(item["p10"], item["p50"], item["p90"]):
        if not low <= mid <= high or high - low > max(12, mid / 5):
            raise ValueError(f"non-uniform patch in {source}, fill the sample with one colour")


def flat_field(dark, flat, rotated):
    """Estimate relative response in sensor coordinates, with the handset rotated for pass two."""
    for item in (dark, flat, rotated):
        if any(item[key] != dark[key] for key in ("side", "size", "format", "exposure", "gain")):
            raise ValueError("mixed cameras, modes or exposure settings")
        if len(item["flat48"]) != 63:
            raise ValueError("need the complete 9 by 7 grid from the flat option")
    width, height = dark["size"]
    order = BAYER[dark["format"]]
    red, blue = order.index("R"), order.index("B")
    g1, g2 = (i for i, c in enumerate(order) if c == "G")
    passes = ([], [])
    for i, cells in enumerate(zip(*(item["flat48"] for item in (dark, flat, rotated)))):
        row, col = divmod(i, 9)
        xy = [col * (width - 48) // 8 & ~1, row * (height - 48) // 6 & ~1]
        for cell in cells:
            if cell["xy"] != xy:
                raise ValueError(f"mismatched sensor grid at {xy}")
            check_patch(cell, xy)
        black = cells[0]["p50"]
        if max(black) > 128 or max(black) - min(black) > 12:
            raise ValueError(f"invalid dark reference at {xy}")
        for response, light in zip(passes, cells[1:]):
            if max(light["p90"]) >= 1008:
                raise ValueError(f"clipped flat reference at {xy}")
            signal = [v - pedestal for v, pedestal in zip(light["p50"], black)]
            green = statistics.mean((signal[g1], signal[g2]))
            if min(signal) < 48 or abs(signal[g1] - signal[g2]) > max(8, .1 * green):
                raise ValueError(f"dark flat or inconsistent green sites at {xy}")
            response.append(signal)
    # Remove global intensity differences, then take the geometric mean in
    # sensor coordinates. A linear gradient in log light changes sign on rotation.
    centres = [p[31] for p in passes]
    if min(centres[0] + centres[1]) < 96:
        raise ValueError("flat centre too dim")
    if any(abs(math.log2(x / y)) > .25 for x, y in zip(*centres)):
        raise ValueError("central light changed between passes")
    rows, disagreement = [], 0
    for i, samples in enumerate(zip(*passes)):
        a, b = [[math.log2(v / c) for v, c in zip(signal, centre)]
                for signal, centre in zip(samples, centres)]
        disagreement = max(disagreement, max(abs(x - y) for x, y in zip(a, b)))
        response = [(x + y) / 2 for x, y in zip(a, b)]
        green = math.log2((2 ** response[g1] + 2 ** response[g2]) / 2)
        rows.append({"xy": dark["flat48"][i]["xy"], "greenEV": round(green, 5),
                     "redVsGreenEV": round(response[red] - green, 5),
                     "blueVsGreenEV": round(response[blue] - green, 5),
                     "relativePhaseGains": [round(2 ** -v, 5) for v in response]})
    if disagreement > .18:
        raise ValueError("spatial mismatch exceeds 0.18 EV, check illumination and rotation")
    return {"side": dark["side"], "size": dark["size"], "bayerAssumed": order,
            "coordinates": "sensor top-left, 48x48 cells", "grid": [9, 7],
            "maxPassDifferenceEV": round(disagreement, 5),
            "cornerGreenEV": [rows[i]["greenEV"] for i in (0, 8, 62, 54)],
            "maxAbsColourEV": max(abs(r[c]) for r in rows for c in ("redVsGreenEV", "blueVsGreenEV")),
            "cells": rows, "scope": "diagnostic only, no gains applied"}


def calibrate(dark, gray, red, blue):
    for item in (gray, red, blue):
        if any(item[key] != dark[key] for key in ("side", "size", "format", "exposure", "gain")):
            raise ValueError("mixed cameras, modes or exposure settings")
        if max(item["p90"]) >= 1008:
            raise ValueError("clipped patch, use a lower exposure or dimmer light")
    black = dark["p50"]
    if max(black) - min(black) > 12 or max(black) > 128:
        raise ValueError("invalid dark reference, cover the lens completely")
    neutral = [x - y for x, y in zip(gray["p50"], black)]
    if min(neutral) < 32:
        raise ValueError("gray reference too dark")

    def peak(patch):
        response = [(x - y) / z for x, y, z in zip(patch["p50"], black, neutral)]
        first, second = sorted(response, reverse=True)[:2]
        if first < 0.1 or first < 1.18 * second:
            raise ValueError("colour patch is too dark or ambiguous")
        return response.index(first)

    r, b = peak(red), peak(blue)
    if r + b != 3:
        raise ValueError("red and blue peaks must be on opposite Bayer diagonals")
    order = ["G"] * 4
    order[r], order[b] = "R", "B"
    greens = [level for level, channel in zip(neutral, order) if channel == "G"]
    green = statistics.mean(greens)
    if abs(greens[0] - greens[1]) > max(6, 0.08 * green):
        raise ValueError("green phases disagree, check target uniformity or lighting")
    gains = [green / neutral[r], green / neutral[b]]
    if any(not 0.5 <= gain <= 4.0 for gain in gains):
        raise ValueError("reference white exceeds the supported gain range")
    actual = "".join(order)
    expected = BAYER[dark["format"]]
    return {"side": dark["side"], "size": dark["size"], "blackRaw10": black,
            "blackLevel16": round(statistics.median(black) * 64),
            "measuredBayer": actual, "driverBayer": expected, "matches": actual == expected,
            "ColourGains": [round(x, 5) for x in gains]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_subparsers(dest="mode", required=True)
    hal = modes.add_parser("matrices", help="recompute the original HAL colour transforms")
    hal.add_argument("hal", type=Path)
    chart = modes.add_parser("patches", help="use four g9209-camera-check logs under constant light")
    for label in ("dark", "gray", "red", "blue"):
        chart.add_argument(label, type=Path)
    chart.add_argument("--exposure", type=int, default=256, help="fixed RAW shutter in sensor lines")
    flat = modes.add_parser("flat", help="analyse dark and two flat fields with handset rotation")
    for label in ("dark", "flat", "rotated"):
        flat.add_argument(label, type=Path)
    flat.add_argument("--exposure", type=int, default=256, help="fixed RAW shutter in sensor lines")
    args = parser.parse_args()
    try:
        if args.mode != "matrices" and not 4 <= args.exposure <= 3164:
            raise ValueError("outside the supported RAW10 exposure range")
        if args.mode == "matrices":
            result = matrices(args.hal)
        elif args.mode == "flat":
            if args.flat.samefile(args.rotated):
                raise ValueError("need two independent flat captures with a 180-degree rotation")
            result = flat_field(*(read_patch(path, args.exposure)
                                  for path in (args.dark, args.flat, args.rotated)))
        else:
            result = calibrate(*(read_patch(path, args.exposure)
                                 for path in (args.dark, args.gray, args.red, args.blue)))
    except (OSError, ValueError, KeyError, TypeError, AttributeError) as err:
        parser.exit(1, f"calibration failed ({err})\n")
    print(json.dumps(result, indent=2))
    if result.get("matches") is False:
        parser.exit(2, "measured Bayer pattern disagrees with the driver\n")


if __name__ == "__main__":
    main()
