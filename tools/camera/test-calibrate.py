#!/usr/bin/env python3
"""Validate real RAW logger output against known shading, light gradients and CFA order."""

from copy import deepcopy
import json
from pathlib import Path
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
import calibrate


def reject(action):
    try:
        action()
    except ValueError:
        return
    raise AssertionError("invalid calibration reference accepted")


def synthetic_patch(levels):
    return {k: list(levels) for k in ("p10", "p50", "p90")}


def test_phase(order, dark):
    black = dark["p50"]

    def sample(r, g, b):
        response = {"R": r, "G": g, "B": b}
        levels = [v + response[c] for v, c in zip(black, order)]
        return {**dark, **synthetic_patch(levels)}

    gray, red, blue = sample(150, 240, 120), sample(320, 62, 18), sample(20, 64, 272)
    result = calibrate.calibrate(dark, gray, red, blue)
    assert result["matches"] and result["ColourGains"] == [1.6, 2.0]
    assert not calibrate.calibrate(dark, gray, blue, red)["matches"]
    reject(lambda: calibrate.calibrate(dark, gray, gray, blue))


def test_flat(patches, root):
    files = [root / label for label in ("upright", "dark", "rotated")]
    for path, data in zip(files, patches):
        path.write_text("Timing checked\n" + data + "\n")
        reject(lambda: calibrate.read_patch(path, 256))
        path.write_text(path.read_text() + "Capture completed, 0 sequence gaps\n")
    flat, dark, rotated = [calibrate.read_patch(path, 256) for path in files]
    order = "GRBG"
    assert dark["p50"] == [62, 63, 64, 65]
    test_phase(order, dark)
    res = calibrate.flat_field(dark, flat, rotated)
    assert res["bayerAssumed"] == order and len(res["cells"]) == 63
    assert max(abs(v + 1) for v in res["cornerGreenEV"]) < .005
    assert abs(res["maxAbsColourEV"] - .25) < .01 and .07 < res["maxPassDifferenceEV"] < .09
    for i in (0, 8, 62, 54):
        r = res["cells"][i]
        assert abs(r["redVsGreenEV"] + .25) < .01 and abs(r["blueVsGreenEV"] - .125) < .01
        for c, gain in zip(order, r["relativePhaseGains"]):
            assert abs(gain - 2 ** {"R": 1.25, "G": 1, "B": .875}[c]) < .015
    assert res["cells"][31]["relativePhaseGains"] == [1] * 4
    for change in ({"xy": [1, 2]}, synthetic_patch([999] * 4), synthetic_patch([74] * 4),
                   {"p10": [-1] * 4}, synthetic_patch([512] * 4), {"p90": [751] * 4}):
        bad = deepcopy(rotated)
        bad["flat48"][0].update(change)
        reject(lambda: calibrate.flat_field(dark, flat, bad))
    reject(lambda: calibrate.flat_field(dark, flat, dict(rotated, gain=64)))
    reject(lambda: calibrate.flat_field(dark, flat, dict(rotated, flat48=[])))
    script = Path(calibrate.__file__)
    cmd = [sys.executable, "-B", script, "flat", files[1], files[0]]
    assert json.loads(subprocess.check_output([*cmd, files[2]])) == res
    assert subprocess.run([*cmd, files[0]], capture_output=True).returncode == 1
    print("Flat", dark["size"], order, "corner green EV", res["cornerGreenEV"],
          "max colour difference EV", res["maxAbsColourEV"])


records = subprocess.check_output([sys.argv[1], "--flat-fields"], text=True).splitlines()
assert len(records) == 12
with tempfile.TemporaryDirectory() as tmp:
    for index in range(0, 12, 3):
        test_flat(records[index:index + 3], Path(tmp))
print("C RAW logger to calibration: four modes, Bayer order, WB, 9x7 shading, glare and gradient checks passed")
