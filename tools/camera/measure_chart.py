#!/usr/bin/env python3
"""Measure a rectangular colour chart on a finished camera image. Never write the image."""

import argparse
import ctypes as ct
import ctypes.util
import io
import json
from pathlib import Path

import numpy as np
from PIL import Image, ImageCms, ImageOps


class Colour:
    """Use LittleCMS double-precision sRGB -> D50 Lab and CIEDE2000, unit parametric factors."""

    def __init__(self):
        name = ct.util.find_library("lcms2")
        if not name:
            raise RuntimeError("LittleCMS 2 is required")
        self.lib = ct.CDLL(name)
        ptr, u32, f64 = ct.c_void_p, ct.c_uint32, ct.c_double
        for function, result, args in (
            ("cmsCreate_sRGBProfile", ptr, []), ("cmsCreateLab4Profile", ptr, [ptr]),
            ("cmsCloseProfile", ct.c_int, [ptr]),
            ("cmsCreateTransform", ptr, [ptr, u32, ptr, u32, u32, u32]),
            ("cmsDeleteTransform", None, [ptr]),
            ("cmsDoTransform", None, [ptr, ptr, ptr, u32]),
            ("cmsCIE2000DeltaE", f64, [ptr, ptr, f64, f64, f64]),
        ):
            fn = getattr(self.lib, function)
            fn.argtypes, fn.restype = args, result

    def lab(self, rgb):
        data = np.ascontiguousarray(np.asarray(rgb, dtype=np.float64) / 255)
        if data.ndim != 2 or data.shape[1] != 3 or not np.all((0 <= data) & (data <= 1)):
            raise ValueError("invalid sRGB triplets")
        result = np.empty_like(data)
        srgb = self.lib.cmsCreate_sRGBProfile()
        lab = self.lib.cmsCreateLab4Profile(None)
        transform = None
        try:
            if not srgb or not lab:
                raise RuntimeError("cannot create ICC profiles")
            # lcms2.h TYPE_RGB_DBL, TYPE_Lab_DBL and INTENT_RELATIVE_COLORIMETRIC.
            base = (1 << 22) | (3 << 3)
            transform = self.lib.cmsCreateTransform(srgb, base | (4 << 16),
                                                    lab, base | (10 << 16), 1, 0)
            if not transform:
                raise RuntimeError("cannot build the ICC transform")
            self.lib.cmsDoTransform(transform, data.ctypes.data, result.ctypes.data, len(data))
        finally:
            if transform:
                self.lib.cmsDeleteTransform(transform)
            for profile in (srgb, lab):
                if profile:
                    self.lib.cmsCloseProfile(profile)
        return result

    def delta(self, lab, reference):
        a, b = (np.ascontiguousarray(x, dtype=np.float64) for x in (lab, reference))
        if a.shape != b.shape or a.ndim != 2 or a.shape[1] != 3:
            raise ValueError("invalid Lab sample shapes")
        return np.array([self.lib.cmsCIE2000DeltaE(x.ctypes.data, y.ctypes.data, 1, 1, 1)
                         for x, y in zip(a, b)])


def load_photo(path):
    """Apply display orientation and the embedded profile before any measurements."""
    with Image.open(path) as original:
        exif = original.getexif()
        orientation = exif.get(274, 1)
        photo = ImageOps.exif_transpose(original)
        if photo.mode != "RGB":
            raise ValueError("expected an RGB still from cam or Snapshot")
        icc = photo.info.get("icc_profile")
        source = "assumed sRGB (untagged)"
        if icc:
            profile = ImageCms.ImageCmsProfile(io.BytesIO(icc))
            source = ImageCms.getProfileName(profile).strip()
            photo = ImageCms.profileToProfile(photo, profile, ImageCms.createProfile("sRGB"),
                                             renderingIntent=ImageCms.Intent.RELATIVE_COLORIMETRIC)
        return np.asarray(photo), {"exifOrientation": orientation, "inputProfile": source,
                                   "displaySize": list(photo.size)}


def sample(pixels, corners, rows, columns):
    # Project a square grid to the chart quadrilateral. Sample only the central 40% of each cell.
    a, b = [], []
    for (u, v), (x, y) in zip(((0, 0), (1, 0), (1, 1), (0, 1)), corners):
        a.extend([[u, v, 1, 0, 0, 0, -x * u, -x * v],
                  [0, 0, 0, u, v, 1, -y * u, -y * v]])
        b.extend([x, y])
    h = np.append(np.linalg.solve(a, b), 1).reshape(3, 3)
    yy, xx = np.indices((rows, columns))
    dy, dx = np.meshgrid(np.linspace(0.3, 0.7, 11), np.linspace(0.3, 0.7, 11))
    u = (xx.reshape(-1, 1) + dx.ravel()) / columns
    v = (yy.reshape(-1, 1) + dy.ravel()) / rows
    xyw = np.stack((u, v, np.ones_like(u)), axis=-1) @ h.T
    coords = np.rint(xyw[:, :, :2] / xyw[:, :, 2:]).astype(int)
    if np.any(coords < 0) or np.any(coords >= [pixels.shape[1], pixels.shape[0]]):
        raise ValueError("projected samples fall outside the photo")
    values = pixels[coords[:, :, 1], coords[:, :, 0]]
    lo, mid, hi = np.percentile(values, [10, 50, 90], axis=1)
    clip = ((values <= 1) | (values >= 254)).any(axis=2).mean(axis=1)
    return mid, (hi - lo).max(axis=1), clip


def measure(pixels, ref, corners=None):
    rows, cols = ref["rows"], ref["columns"]
    if type(rows) is not int or type(cols) is not int or min(rows, cols) < 2 or rows * cols > 1024:
        raise ValueError("invalid chart dimensions")
    patches = ref["patches"]
    if not isinstance(patches, list) or len(patches) != rows * cols or not all(
            isinstance(p, list) and len(p) == 4 and isinstance(p[0], str) for p in patches):
        raise ValueError("expected [name, channel1, channel2, channel3] for each patch, row-major")
    if len({p[0] for p in patches}) != len(patches):
        raise ValueError("duplicate patch label")
    colour = Colour()
    reference = np.array([p[1:] for p in patches], dtype=np.float64)
    if ref["space"] == "sRGB":
        reference = colour.lab(reference)
    elif ref["space"] != "Lab-D50" or not np.isfinite(reference).all() or \
            np.any((reference[:, 0] < 0) | (reference[:, 0] > 100)) or np.max(abs(reference[:, 1:])) > 200:
        raise ValueError("expected sRGB 0..255 or finite D50 Lab")
    height, width, channels = pixels.shape
    if channels != 3 or pixels.dtype != np.uint8:
        raise ValueError("expected three 8-bit channels")
    if corners is None:
        corners = [[0, 0], [width - 1, 0], [width - 1, height - 1], [0, height - 1]]
    corners = np.asarray(corners, dtype=float).reshape(4, 2)
    if not np.isfinite(corners).all() or np.any(corners < 0) or np.any(corners >= [width, height]):
        raise ValueError("invalid chart corners")
    edge = np.roll(corners, -1, axis=0) - corners
    turn = edge[:, 0] * np.roll(edge[:, 1], -1) - edge[:, 1] * np.roll(edge[:, 0], -1)
    if np.any(turn <= 0) or min(np.linalg.norm(edge, axis=1)) < 5 * max(rows, cols):
        raise ValueError("use a larger convex chart, corners ordered TL TR BR BL in display pixels")
    labels = ("TL", "TR", "BR", "BL")
    candidates = []
    for step in (1, -1):
        for start in range(4):
            order = [(start + step * i) % 4 for i in range(4)]
            mid, spread, clip = sample(pixels, corners[order], rows, cols)
            lab = colour.lab(mid)
            errors = colour.delta(lab, reference)
            candidates.append((float(errors.mean()), order, mid, spread, clip, lab, errors))
    candidates.sort(key=lambda item: item[0])
    best, order, mid, spread, clip, lab, errors = candidates[0]
    margin = candidates[1][0] - best
    neutral = np.linalg.norm(reference[:, 1:], axis=1) < 4
    differences = lab - reference
    return {
        "referenceCornersInPhoto": [labels[i] for i in order],
        "mirrored": order[1] != (order[0] + 1) % 4,
        "ambiguousOrientation": margin < 1.0, "orientationMarginDE00": round(margin, 3),
        "deltaE00": {"mean": round(best, 3), "median": round(float(np.median(errors)), 3),
                     "p95": round(float(np.percentile(errors, 95)), 3),
                     "max": round(float(errors.max()), 3)},
        "neutralMeanLabError": (differences[neutral].mean(axis=0).round(3).tolist()
                                if neutral.any() else None),
        "patches": [{"name": p[0], "sRGB": mid[i].astype(int).tolist(),
                     "deltaE00": round(float(errors[i]), 3),
                     "labError": differences[i].round(3).tolist(),
                     "p90MinusP10": round(float(spread[i]), 1),
                     "clippedFraction": round(float(clip[i]), 4)}
                    for i, p in enumerate(patches)],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("photo", type=Path)
    parser.add_argument("reference", type=Path)
    parser.add_argument("--corners", nargs=8, type=float,
                        help="outer chart grid in displayed image pixels, TL TR BR BL x/y pairs")
    args = parser.parse_args()
    try:
        pixels, info = load_photo(args.photo)
        report = measure(pixels, json.loads(args.reference.read_text()), args.corners)
    except (OSError, ValueError, KeyError, TypeError, RuntimeError, np.linalg.LinAlgError,
            ImageCms.PyCMSError) as err:
        parser.exit(1, f"Chart measurement stopped: {err}\n")
    print(json.dumps({**info, **report}, indent=2, ensure_ascii=False, allow_nan=False))


if __name__ == "__main__":
    main()
