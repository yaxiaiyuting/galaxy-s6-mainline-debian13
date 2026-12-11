#!/usr/bin/env python3
"""Estimate an optional S5K4E6 transform from two uncorrected, locked-light cam PPMs."""

import argparse
import json
from pathlib import Path

import numpy as np

from calibrate import XYZ_D50_TO_SRGB
from measure_chart import Colour, load_photo, measure


def linear(rgb):
    v = np.asarray(rgb, dtype=float) / 255
    return np.where(v <= 0.04045, v / 12.92, ((v + 0.055) / 1.055) ** 2.4)


def encoded(rgb):
    v = np.clip(rgb, 0, 1)
    return 255 * np.where(v <= 0.0031308, 12.92 * v, 1.055 * v ** (1 / 2.4) - 0.055)


def reference_values(ref, colour):
    # measure() already checked dimensions, patch order, ranges and finiteness.
    data = np.array([p[1:] for p in ref["patches"]], dtype=float)
    if ref["space"] == "sRGB":
        return linear(data), colour.lab(data)
    light, a, b = data.T
    y = (light + 16) / 116
    f = np.column_stack((y + a / 500, y, y - b / 200))
    d = 6 / 29
    xyz = np.where(f > d, f ** 3, 3 * d ** 2 * (f - 4 / 29)) * [0.9642, 1.0, 0.8249]
    rgb = xyz @ np.asarray(XYZ_D50_TO_SRGB).T
    if rgb.min() < -0.003 or rgb.max() > 1.003:
        raise ValueError("D50 reference outside sRGB gamut")
    return np.clip(rgb, 0, 1), data


def chart(path, ref, corners):
    with path.open("rb") as fp:
        if fp.read(3) != b"P6\n":
            raise ValueError("use uncorrected cam BGR888 PPM captures, no JPEG or edited images")
    image, _ = load_photo(path)
    report = measure(image, ref, corners)
    if report["ambiguousOrientation"] or report["mirrored"]:
        raise ValueError("check chart orientation and mirroring before fitting colour")
    if any(p["clippedFraction"] > 0.01 or p["p90MinusP10"] > 24 for p in report["patches"]):
        raise ValueError("clipped or uneven chart, check focus, exposure and lighting")
    return np.array([p["sRGB"] for p in report["patches"]], dtype=float), image


def fit(first, second, ref):
    """Constrain every row sum to one so a neutral stays neutral at any level."""
    colour = Colour()
    target, lab = reference_values(ref, colour)
    neutral = (np.linalg.norm(lab[:, 1:], axis=1) < 4) & (lab[:, 0] >= 20)
    chromatic = np.flatnonzero(np.linalg.norm(lab[:, 1:], axis=1) >= 8)
    if neutral.sum() < 3 or len(chromatic) < 12:
        raise ValueError("need at least three usable greys and twelve chromatic patches")
    for pixels in (first, second):
        error = colour.delta(colour.lab(pixels[neutral]), lab[neutral])
        if np.median(error) > 3 or error.max() > 6:
            raise ValueError("set exposure, black level and neutral gains before fitting colour")
    drift = colour.delta(colour.lab(first), colour.lab(second))
    if np.median(drift) > 2 or np.percentile(drift, 95) > 5:
        raise ValueError("colour changed between shots, check lighting and locked controls")
    # Keep every third colour out of the fit. Score only those colours on the second shot.
    held = chromatic[::3]
    train = np.setdiff1d(chromatic, held)
    x = linear(first[train])
    design = x[:, [0, 2]] - x[:, 1:2]
    if np.linalg.cond(design) > 12 or np.linalg.svd(design, compute_uv=False)[1] < 0.08:
        raise ValueError("insufficient independent colour variation")
    gram = design.T @ design
    weights = np.linalg.solve(gram + np.eye(2) * (0.0001 * np.trace(gram)),
                              design.T @ (target[train] - x))
    matrix = np.eye(3) + np.column_stack((weights[0], -weights.sum(axis=0), weights[1]))
    matrix = np.round(matrix, 7)
    diagonal = np.diag(matrix)
    other = matrix[~np.eye(3, dtype=bool)]
    if (diagonal.min() < 0.6 or diagonal.max() > 2.5 or other.min() < -1.5 or other.max() > 0.75 or
            not 0.25 <= np.linalg.det(matrix) <= 6):
        raise ValueError("unsafe or degenerate transform, check Bayer order and reference")
    predicted = linear(second) @ matrix.T
    if predicted.min() < -0.005 or predicted.max() > 1.005:
        raise ValueError("transform would clip a reference patch")
    before = colour.delta(colour.lab(second), lab)
    after = colour.delta(colour.lab(np.rint(encoded(predicted))), lab)
    if (after[held].mean() > min(before[held].mean() - 0.5, before[held].mean() * 0.9) or
            np.percentile(after[held], 95) > np.percentile(before[held], 95) or
            after[neutral].max() > before[neutral].max() + 1):
        raise ValueError("no reliable improvement on held-out colours or neutral error increased")

    def summary(errors):
        return {"mean": round(float(errors[held].mean()), 3),
                "p95": round(float(np.percentile(errors[held], 95)), 3)}

    return {"s5k4e6Matrix": matrix.ravel().tolist(), "trainingPatches": len(train),
            "heldOut": [ref["patches"][i][0] for i in held],
            "heldOutDE00": {"before": summary(before), "predicted": summary(after)},
            "scope": "candidate for this light only, verify with a new capture before use"}


def from_files(train, verify, ref, train_corners=None, verify_corners=None):
    first, a = chart(train, ref, train_corners)
    second, b = chart(verify, ref, verify_corners)
    if np.array_equal(a, b):
        raise ValueError("two distinct captures required")
    return fit(first, second, ref)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("train", type=Path)
    parser.add_argument("verify", type=Path)
    parser.add_argument("reference", type=Path, help="same reference as measure_chart.py")
    for name in ("train", "verify"):
        parser.add_argument(f"--{name}-corners", type=float, nargs=8, help="TL TR BR BL in display pixels")
    args = parser.parse_args()
    try:
        ref = json.loads(args.reference.read_text())
        report = from_files(args.train, args.verify, ref, args.train_corners, args.verify_corners)
        print(json.dumps(report, allow_nan=False, indent=2))
    except (OSError, ValueError, TypeError, KeyError, RuntimeError, np.linalg.LinAlgError) as exc:
        parser.exit(1, f"Front colour fit stopped: {exc}\n")


if __name__ == "__main__":
    main()
