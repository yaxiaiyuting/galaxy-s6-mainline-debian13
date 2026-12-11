#!/usr/bin/env python3
"""Inspect a running GNOME Snapshot preview. Do not open cameras, switch sensors or save images."""

import argparse
import json
import os
from pathlib import Path
import stat
import subprocess
import time

from receiver_status import counters

MODEL = "Samsung Galaxy S6 (SM-G9209 / zeroflte)"
CAMERAS = {"front": ("s5k4e6", "front", 90), "rear": ("s5k2p2", "back", 270)}
RGB = {"RGB", "BGR", "RGBA", "BGRA", "RGBx", "BGRx"}
# Numeric fallbacks in PipeWire 1.4.2 pw-dump when the SPA enum has no debug names.
SRGB = {"colorRange": (1, "0-255"), "colorMatrix": (1, "rgb"),
        "transferFunction": (7, "srgb"), "colorPrimaries": (1, "bt709")}
APP = "org.gnome.Snapshot"


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def props(item):
    return item.get("info", {}).get("props", {})


def serial(item):
    return int(props(item)["object.serial"])


def by_type(items, kind):
    return {obj["id"]: obj for obj in items if obj.get("type") == "PipeWire:Interface:" + kind}


def is_snapshot(node, clients):
    p = props(node)
    client = props(clients.get(int(p.get("client.id", -1)), {}))
    return any(values.get(key) == APP for values in (p, client)
               for key in ("application.id", "application.name", "node.name", "media.name"))


def active_formats(item):
    # Never use EnumFormat. It describes possibilities, including unused modes.
    return item.get("info", {}).get("params", {}).get("Format", [])


def colour_fields(fmt):
    present = set()
    for key, (number, name) in SRGB.items():
        raw = fmt.get(key, "")
        # PipeWire 1.4.2 has no per-field enum table for these SPA_TYPE_Id
        # properties. pw-dump then uses the generic SPA type names for 1/7.
        if isinstance(raw, str) and raw == {1: "None", 7: "Double"}[number]:
            present.add(key)
            continue
        value = str(raw).lower()
        if value in ("", "0", "unknown", "id-00000000"):
            continue
        require(value in (str(number), name, f"id-{number:08x}"), f"incompatible {key}")
        present.add(key)
    return present


def layout(fmt):
    require(fmt.get("mediaType") == "video" and fmt.get("mediaSubtype") == "raw",
            "expected uncompressed video")
    size = fmt["size"]
    w, h = size["width"], size["height"]
    require(type(w) is int and type(h) is int and 0 < w <= 5328 and 0 < h <= 5328,
            "invalid video size")
    return fmt["format"], w, h


def video_route(items, side, strict=False):
    nodes = by_type(items, "Node")
    clients = by_type(items, "Client")
    devices = by_type(items, "Device")
    ports = by_type(items, "Port")
    incoming = {}
    for link in by_type(items, "Link").values():
        info = link["info"]
        fmt = info.get("format") or {}
        if info.get("state") != "active" or fmt.get("mediaType") != "video":
            continue
        incoming.setdefault(info["input-node-id"], []).append(link)
    sinks = [key for key, obj in nodes.items() if key in incoming and is_snapshot(obj, clients)]
    require(len(sinks) == 1, "expected one active Snapshot video input")
    node_id = sinks[0]
    visited, route = set(), []
    while True:
        require(node_id not in visited and len(visited) < 12, "ambiguous or cyclic preview path")
        visited.add(node_id)
        node = nodes[node_id]
        info = node["info"]
        require(info["state"] == "running" and not info.get("error"), "inactive or failed video node")
        route.append(("node", serial(node)))
        p = props(node)
        if p.get("media.class") == "Video/Source" and p.get("device.api") == "libcamera":
            break
        links = incoming.get(node_id, [])
        require(len(links) == 1, "missing or mixed video inputs")
        link = links[0]
        edge = link["info"]
        require(not edge.get("error"), "video link error")
        fmt = edge["format"]
        route.append(("link", serial(link), *layout(fmt)))
        node_id = edge["output-node-id"]
    require(len(route) >= 3, "no camera-to-Snapshot link")
    device = devices[int(p["device.id"])]
    model, location, rotation = CAMERAS[side]
    d = props(device)
    require(d.get("device.api") == "libcamera", "unrelated camera device")
    for key, expected in (("device.product.name", model), ("api.libcamera.location", location),
                          ("api.libcamera.rotation", str(rotation))):
        seen = {str(obj[key]) for obj in (p, d) if key in obj}
        require(seen == {expected}, f"wrong or missing {key} for {side}")
    fmt_name, width, height = layout(fmt)
    require(fmt_name in RGB, "expected a SoftISP RGB format")
    rate = fmt["framerate"]
    num, denom = rate["num"], rate["denom"]
    require(type(num) is int and type(denom) is int and num > 0 and denom > 0, "invalid negotiated rate")
    tags = colour_fields(fmt)
    tagged = {"link"} if tags == SRGB.keys() else set()
    source_port = ports.get(edge["output-port-id"], {})
    if source_port:
        require(int(props(source_port)["node.id"]) == node_id and
                source_port["info"]["direction"] == "output", "wrong video port")
    for name, obj in (("node", node), ("port", source_port)):
        for current in active_formats(obj):
            if current.get("mediaType") != "video":
                continue
            require(layout(current) == (fmt_name, width, height), "stale active video format")
            if colour_fields(current) == SRGB.keys():
                tagged.add(name)
    require(tagged or not strict, "missing full-range sRGB tags on active camera format")
    return {"side": side, "model": model, "location": location, "mountRotation": rotation,
            "expectedGstTag": f"rotate-{360 - rotation}", "previewMirrorExpected": side == "front",
            "format": fmt_name, "size": [width, height], "negotiatedRate": [num, denom],
            "sRGBDeclaredOn": sorted(tagged), "intermediateNodes": len(visited) - 2,
            "_identity": (serial(device), tuple(route))}


def sample(side, strict):
    raw = subprocess.run(["pw-dump", "-N"], capture_output=True, text=True, timeout=8, check=True)
    # Keep only the selected route. Do not save or print the session graph.
    route = video_route(json.loads(raw.stdout), side, strict)
    stats = counters(side)
    return time.monotonic(), route, stats


def summary(samples):
    t0, route, start = samples[0]
    elapsed = samples[-1][0] - t0
    require(len(samples) >= 3 and elapsed > 0, "insufficient preview interval")
    for (ta, a, prev), (tb, b, curr) in zip(samples, samples[1:]):
        require(a == b and start[0] == curr[0], "camera, format or session changed")
        require(tb > ta and curr[1] > prev[1] and curr[2] >= prev[2], "stalled or reset frame counters")
    last = samples[-1][2]
    completed = last[1] - start[1]
    report = {key: value for key, value in route.items() if not key.startswith("_")}
    report.update(seconds=round(elapsed, 3), receiverFrames=completed,
                  discardFrames=last[2] - start[2], receiverFps=round(completed / elapsed, 2),
                  scope="active Snapshot route and successful sensor buffers, not display or file verification")
    return report


def desktop_session():
    # This phone's GNOME session can run as uid 0. Check the owner of the
    # active PipeWire socket instead of inferring a session from the UID.
    uid = os.geteuid()
    directory = Path(f"/run/user/{uid}")
    require(os.environ.get("XDG_RUNTIME_DIR") == str(directory),
            "select the active GNOME user's XDG_RUNTIME_DIR")
    require(os.environ.get("PIPEWIRE_REMOTE", "pipewire-0") == "pipewire-0" and
            os.environ.get("PIPEWIRE_RUNTIME_DIR", str(directory)) == str(directory),
            "expected the local desktop PipeWire server")
    runtime = directory.lstat()
    server = (directory / "pipewire-0").lstat()
    require(runtime.st_uid == server.st_uid == uid and stat.S_ISDIR(runtime.st_mode) and
            stat.S_ISSOCK(server.st_mode), "wrong GNOME runtime or PipeWire socket owner")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("side", choices=CAMERAS)
    parser.add_argument("--seconds", type=int, default=3, choices=range(2, 11))
    parser.add_argument("--require-srgb", action="store_true", help="require complete sRGB metadata")
    args = parser.parse_args()
    try:
        require(os.uname().machine == "aarch64" and
                Path("/proc/device-tree/model").read_bytes().rstrip(b"\0").decode() == MODEL,
                "wrong camera target")
        desktop_session()
        samples = [sample(args.side, args.require_srgb)]
        for _ in range(args.seconds):
            time.sleep(1)
            samples.append(sample(args.side, args.require_srgb))
        print(json.dumps(summary(samples), allow_nan=False))
    except (OSError, KeyError, ValueError, TypeError, subprocess.SubprocessError) as err:
        parser.exit(1, f"Preview check stopped: {err}\n")


if __name__ == "__main__":
    main()
