"""Synthetic round trip for the actual ARM64 IPA, debayer, cam PPM writer and chart tool."""

import json
import struct

import numpy as np
from PIL import Image, ImageCms

from measure_chart import Colour, load_photo, measure

# Deliberately synthetic sRGB values, not the measured reflectances of a commercial chart.
RGB = np.array([
    [52, 33, 20], [212, 163, 133], [68, 100, 181], [81, 112, 62], [148, 142, 211], [71, 178, 157],
    [218, 114, 32], [62, 79, 176], [177, 59, 74], [80, 44, 111], [155, 185, 52], [225, 170, 40],
    [42, 47, 159], [54, 149, 72], [196, 42, 40], [220, 199, 46], [185, 64, 149], [38, 144, 183],
    [228, 228, 228], [196, 196, 196], [158, 158, 158], [118, 118, 118], [81, 81, 81], [41, 41, 41],
], dtype=np.uint8)
REFERENCE = {"rows": 4, "columns": 6, "space": "sRGB",
             "patches": [[str(i), *rgb] for i, rgb in enumerate(RGB.tolist())]}


def prepare(work, matrices):
    """Invert independently extracted HAL matrices; test the front with the same synthetic gains."""
    cal = json.loads(matrices.read_text())
    srgb = RGB.astype(float) / 255
    linear = np.where(srgb <= 0.04045, srgb / 12.92, ((srgb + 0.055) / 1.055) ** 2.4)
    y, x = np.indices((128, 196))
    patch = y // 32 * 6 + np.clip(x - 2, 0, 191) // 32
    phases = 1 + y % 2 - x % 2  # GRBG maps the top-left green to channel 1.
    for sensor in ("s5k4e6", "s5k2p2"):
        for light in ("D65", "A"):
            gain_r, gain_b = cal[light]["gainR"], cal[light]["gainB"]
            matrix = cal[light]["matrix"] if sensor == "s5k2p2" else cal["front"]
            signals = np.linalg.solve(matrix, linear.T).T / [gain_r, 1, gain_b]
            assert signals.min() > 0 and signals.max() < 0.97
            raw = np.rint(64 + 959 * signals[patch, phases]).astype("<u2")
            (work / f"{sensor}-{light}.raw").write_bytes(
                struct.pack("<ff", gain_r, gain_b) + raw.tobytes())


def verify(work):
    colour = Colour()
    # Standard CIEDE2000 cross-check, including the hue wrap near 180 degrees.
    value = colour.delta([[50, 2.6772, -79.7751]], [[50, 0, -82.7485]])[0]
    assert abs(value - 2.0425) < 0.0001
    for sensor in ("s5k4e6", "s5k2p2"):
        for light in ("D65", "A"):
            pixels, info = load_photo(work / f"{sensor}-{light}.ppm")
            assert info["displaySize"] == [192, 128]
            report = measure(pixels, REFERENCE)
            error = report["deltaE00"]
            print(f"Synthetic {sensor} {light} 24-patch PPM DE00 {error}")
            assert report["referenceCornersInPhoto"] == ["TL", "TR", "BR", "BL"]
            assert not report["ambiguousOrientation"] and error["mean"] < 1 and error["max"] < 3
            assert all(p["clippedFraction"] == 0 and p["p90MinusP10"] == 0 for p in report["patches"])

    # Exercise all eight orientations and the D50 Lab reference path independently of the driver.
    known = RGB.reshape(4, 6, 3).repeat(32, axis=0).repeat(32, axis=1)
    lab_ref = dict(REFERENCE, space="Lab-D50", patches=[
        [str(i), *values] for i, values in enumerate(colour.lab(RGB).tolist())])
    corners = ["TL", "TR", "BR", "BL"]
    for mirror in [False, True]:
        for k in range(4):
            image = np.rot90(known[:, ::-1] if mirror else known, k)
            report = measure(image, lab_ref)
            expected = [corners[((1 - i if mirror else i) - k) % 4] for i in range(4)]
            assert report["referenceCornersInPhoto"] == expected
            assert report["deltaE00"]["max"] == 0 and report["mirrored"] == mirror
    assert measure(np.full_like(known, 118), REFERENCE)["ambiguousOrientation"]
    # Colour-managed JPEG with EXIF orientation and ICC, like a saved photo.
    profile = ImageCms.ImageCmsProfile(ImageCms.createProfile("sRGB")).tobytes()
    exif = Image.Exif()
    exif[274] = 6
    path = work / "synthetic.jpg"
    Image.fromarray(known).save(path, quality=98, subsampling=0, exif=exif, icc_profile=profile)
    pixels, info = load_photo(path)
    assert info["displaySize"] == [128, 192] and info["exifOrientation"] == 6
    assert "srgb" in info["inputProfile"].lower()
    report = measure(pixels, REFERENCE)
    assert report["referenceCornersInPhoto"] == ["TR", "BR", "BL", "TL"]
    assert report["deltaE00"]["mean"] < 1
    for corners in ([0, 0] * 4, [0, 0, -5, 20, 181, 118, 0, 120],
                    [0, 0, 182, 0, 0, 121, 191, 127]):
        try:
            measure(known, REFERENCE, corners)
        except ValueError:
            pass
        else:
            raise AssertionError("accepted invalid chart geometry")
    print("Synthetic chart orientation x8, ambiguous scene, geometry, D50 Lab, ICC and JPEG EXIF passed")


def verify_front_fit(work, tuning, render):
    """Fit on two simulated front captures. Use a third, different palette for the final check."""
    import fit_front_colour as fit

    directory = work / "measured"
    directory.mkdir()
    ground = np.array([[1.35, -0.25, -0.10], [-0.15, 1.25, -0.10], [-0.025, -0.25, 1.275]])
    gains = [1.5, 1, 1.75]
    y, x = np.indices((128, 196))
    patch = y // 32 * 6 + np.clip(x - 2, 0, 191) // 32
    phase = 1 + y % 2 - x % 2

    def fixture(name, rgb, exposure):
        signals = np.linalg.solve(ground, fit.linear(rgb).T).T * exposure / gains
        assert signals.min() > 0 and signals.max() < 0.97
        raw = np.rint(64 + 959 * signals[patch, phase]).astype("<u2")
        path = directory / name
        path.with_suffix(".raw").write_bytes(struct.pack("<ff", gains[0], gains[2]) + raw.tobytes())
        render("front", tuning, path)
        return path.with_suffix(".ppm")

    train = fixture("train", RGB, 1.0)
    verify = fixture("verify", RGB, 1.005)
    report = fit.from_files(train, verify, REFERENCE)
    matrix = np.array(report["s5k4e6Matrix"]).reshape(3, 3)
    assert np.max(abs(matrix - ground)) < 0.015
    assert len(report["heldOut"]) == 6 and report["trainingPatches"] == 12
    lab = dict(REFERENCE, space="Lab-D50", patches=[
        [str(i), *values] for i, values in enumerate(Colour().lab(RGB).tolist())])
    alternative = fit.from_files(train, verify, lab)
    assert np.max(abs(np.array(alternative["s5k4e6Matrix"]) - matrix.ravel())) < 0.002

    def reject(function, *args):
        try:
            function(*args)
        except ValueError:
            return
        raise AssertionError("accepted an invalid or unhelpful calibration")

    reject(fit.from_files, train, train, REFERENCE)
    reject(fit.from_files, train, work / "synthetic.jpg", REFERENCE)
    reject(fit.fit, RGB, RGB, REFERENCE)
    reject(fit.fit, RGB, RGB * 0.65, REFERENCE)
    reject(fit.fit, RGB, RGB[:, ::-1], REFERENCE)
    reject(fit.fit, RGB, RGB, dict(lab, patches=[["0", 45, 120, 90], *lab["patches"][1:]]))
    template = (tuning / "s5k4e6.yaml").read_text()
    assert template.count("sRGB: true") == 1 and "s5k4e6Matrix" not in template

    def stage(model, values):
        proposed = "sRGB: true\n      s5k4e6Matrix: " + json.dumps(values)
        (directory / (model + ".yaml")).write_text(template.replace("sRGB: true", proposed))

    for invalid in ([1, 2], [0.6, 0.4, 0, 0.4, 0.6, 0, 0, 0, 1], [2, 0, 0, 0, 1, 0, 0, 0, 1]):
        stage("s5k4e6", invalid)
        render("reject", directory, "s5k4e6")
    stage("s5k2p2", report["s5k4e6Matrix"])
    render("reject", directory, "s5k2p2")
    stage("s5k4e6", report["s5k4e6Matrix"])
    other = np.roll(RGB, 1, axis=1)
    independent = dict(REFERENCE, patches=[[str(i), *rgb] for i, rgb in enumerate(other.tolist())])
    validation = fixture("validation", other, 1.0)
    before = measure(load_photo(validation)[0], independent)["deltaE00"]
    out = render("corrected", directory, validation.with_suffix(""))
    actual = np.array([float(v) for v in next(line for line in out.splitlines()
                                              if line.startswith("FRONT_CCM ")).split()[1:]]).reshape(3, 3)
    assert np.max(abs((actual - matrix) * gains)) <= 0.5 / 1024 + 1e-6
    after = measure(load_photo(validation)[0], independent)["deltaE00"]
    assert after["mean"] < 1 and after["max"] < 3 and before["mean"] > 3
    print(f"Front synthetic fit 12 training colours, 6 held out {report['heldOutDE00']}")
    print(f"Front independent palette, 4 additional ARM64 RAW10 frames, mean DE00 {before['mean']} "
          f"-> {after['mean']}, max {after['max']}. Invalid and wrong-sensor tuning rejected")
