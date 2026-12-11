#!/usr/bin/env python3
"""Synthetic pw-dump graphs and read-only receiver counters, no live session required."""

from copy import deepcopy
import json
from pathlib import Path
import sys
import tempfile
from unittest import mock

sys.dont_write_bytecode = True
import snapshot_check as check


def reject(func, *args):
    try:
        func(*args)
    except (ValueError, KeyError):
        return
    raise AssertionError("invalid preview accepted")


def obj(kind, index, props, **info):
    return {"type": "PipeWire:Interface:" + kind, "id": index,
            "info": {"props": {**props, "object.serial": 1000 + index}, **info}}


def graph(side, bridge):
    model, location, rotation = check.CAMERAS[side]
    # Same link format as the archived 48.0.1 front preview, plus candidate colour tags.
    raw = {"mediaType": "video", "mediaSubtype": "raw", "format": "RGBA",
           "size": {"width": 1920, "height": 1080}, "framerate": {"num": 30, "denom": 1}}
    rgb = dict(raw, **{k: f"id-{n:08x}" for k, (n, _) in check.SRGB.items()})
    links = [obj("Link", 71, {}, state="active", format=raw, **{
        "output-node-id": 59, "input-node-id": 88 if bridge else 65, "output-port-id": 60})]
    if bridge:
        links.extend([obj("Node", 88, {"media.class": "Video/Filter"}, state="running"),
                      obj("Link", 72, {}, state="active", format=deepcopy(raw), **{
                          "output-node-id": 88, "input-node-id": 65, "output-port-id": 89})])
    return [obj("Device", 56, {"device.api": "libcamera", "device.product.name": model,
                               "api.libcamera.location": location, "api.libcamera.rotation": rotation}),
            obj("Node", 59, {"device.api": "libcamera", "device.id": "56", "media.class": "Video/Source",
                             "node.name": "libcamera_input._base_i2c-camera-front_camera_35"
                             if side == "front" else "libcamera_input.platform_i2c_custom"},
                state="running", params={"EnumFormat": [{"format": "BGR"}]}),
            obj("Node", 65, {"media.class": "Stream/Input/Video", "client.id": 80}, state="running"),
            obj("Client", 80, {"application.name": "org.gnome.Snapshot"}),
            obj("Port", 60, {"node.id": 59}, direction="output", params={"Format": [rgb]}),
            obj("Link", 90, {}, state="active", format={"mediaType": "audio"},
                **{"input-node-id": 65, "output-node-id": 81}), *links]


for side in check.CAMERAS:
    other = "rear" if side == "front" else "front"
    for bridge in (False, True):
        data = graph(side, bridge)
        route = check.video_route(data, side, True)
        assert route["sRGBDeclaredOn"] == ["port"] and route["intermediateNodes"] == int(bridge)
        assert route["expectedGstTag"] == ("rotate-270" if side == "front" else "rotate-90")
        assert route["previewMirrorExpected"] == (side == "front")
        reject(check.video_route, data, other)
        # Exact field spellings from the phone's PipeWire 1.4.2 pw-dump.
        actual = deepcopy(data)
        fmt = actual[6]["info"]["format"]
        fmt.update(colorRange="None", colorMatrix="None", transferFunction="Double", colorPrimaries="None")
        assert check.video_route(actual, side, True)["sRGBDeclaredOn"] == ["link", "port"]
        for key, value in (("colorRange", None), ("transferFunction", "None"),
                           ("colorMatrix", "Bool"), ("colorPrimaries", "Double")):
            reject(check.colour_fields, dict(fmt, **{key: value}))
        for index, key, change in [(6, "state", "paused"), (1, "state", "idle"), (2, "error", "fault"),
                                    (6, "output-node-id", 65), (6, "format", None)]:
            bad = deepcopy(data)
            bad[index]["info"][key] = change
            reject(check.video_route, bad, side)
        for index, key, change in [(0, "api.libcamera.rotation", 0), (0, "api.libcamera.location", "external"),
                                    (3, "application.name", "other"), (0, "device.product.name", "uvc"),
                                    (4, "node.id", 95)]:
            bad = deepcopy(data)
            bad[index]["info"]["props"][key] = change
            reject(check.video_route, bad, side)
        bad = deepcopy(data)
        bad[6]["info"]["format"]["colorRange"] = "16-235"
        reject(check.video_route, bad, side)
        bad = deepcopy(data)
        bad[4]["info"]["params"]["Format"][0]["format"] = "RGB"
        reject(check.video_route, bad, side)
        bad = deepcopy(data)
        bad[4]["info"]["params"]["EnumFormat"] = bad[4]["info"]["params"].pop("Format")
        reject(check.video_route, bad, side, True)
        assert check.video_route(bad, side)["sRGBDeclaredOn"] == []
        bad = deepcopy(data)
        bad.append(obj("Link", 94, {}, **{k: v for k, v in bad[6]["info"].items() if k != "props"}))
        reject(check.video_route, bad, side)
        samples = [(1.0 + i, route, (59, 30 * i, 2 * i)) for i in range(3)]
        result = check.summary(samples)
        assert result["receiverFps"] == 30.0 and result["discardFrames"] == 4
        assert "serial" not in json.dumps(result) and "_identity" not in result
        for end in [(59, 30, 3), (60, 60, 4), (59, 35, 0)]:
            reject(check.summary, samples[:2] + [(3, route, end)])
        reject(check.summary, samples[:2] + [(3, dict(route, _identity=1), (59, 60, 4))])
        with mock.patch.object(check.subprocess, "run") as dump, mock.patch.object(check, "counters") as count:
            dump.return_value.stdout = json.dumps(data)
            count.return_value = (32, 8, 4)
            assert check.sample(side, True)[1:] == (route, (32, 8, 4))
            assert dump.call_args.args == (["pw-dump", "-N"],)
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        node = root / "video19"
        node.mkdir()
        (node / "g9209_side").write_text(side)
        status = node / "g9209_last_stop_status"
        status.write_text("0")
        file = node / "g9209_frame_counts"
        file.write_text("19183918 31 12 0 0")
        assert check.counters(side, root) == (19183918, 31, 12)
        reject(check.counters, other, root)
        status.write_text("-110")
        reject(check.counters, side, root)
        status.write_text("0")
        file.write_text("0 31 12 0 0")
        assert check.counters(side, root, running=False, minimum=31) == (0, 31, 12)
        reject(lambda: check.counters(side, root, running=False, minimum=32))
        for invalid in ("1 31 12 0 0", "0 31 12 1 0", "0 31 12 0 1"):
            file.write_text(invalid)
            reject(lambda: check.counters(side, root, running=False))
        for bad in ("0 4 2 0 0", "8 1 0 1 0", "10 52 1 0 1", "5 1 0 0", "4 -1 0 0 0"):
            file.write_text(bad)
            reject(check.counters, side, root)
print("Snapshot graph simulation: both sensors, direct/filter paths, active sRGB, stale formats, stalls and errors passed")
