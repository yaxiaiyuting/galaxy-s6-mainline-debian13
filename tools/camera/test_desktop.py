"""Drive Snapshot 48.0.1's GStreamer image path with synthetic ARM64 SoftISP output.

No real camera, microphone, display or desktop session is opened. The host
GStreamer runtime can differ from Debian on the handset. Only use a trusted
local build-spa.py output directory, as this test executes its test binary.
"""

import hashlib
from pathlib import Path
import shlex
import subprocess

import gi
import numpy as np
from PIL import Image

gi.require_version("Gst", "1.0")
from gi.repository import Gst

from measure_chart import load_photo, measure
from test_chart import REFERENCE

HERE = Path(__file__).resolve().parent
LAYOUTS = ["RGB", "BGR", "RGBx", "BGRx", "RGBA", "BGRA"]
MODES = [("s5k4e6", "D65"), ("s5k2p2", "D65"), ("s5k4e6", "A"), ("s5k2p2", "A")]


def bridge(spa, work):
    # Compile the actual PipeWire 1.4.2 caps translator on the host. Only
    # extract the transform map and pure mapper from the source element.
    src = spa / "src"
    gst = src / "src/gst"
    for name, digest in (
            ("gstpipewireformat.c", "035a967a15177cd055678def3ebade2845dd4d8f1d811c54b98d9a1378a38337"),
            ("gstpipewireformat.h", "b0baeb8bbdca7cba55b07148cb40661b0271ed0c5906b061b71b93c342ea908f"),
            ("gstpipewiresrc.c", "5e2bf508ace26a8197f7cae2b6df3b1079e9857670a3ba5ce7b95c5affc9c057")):
        if hashlib.sha256((gst / name).read_bytes()).hexdigest() != digest:
            raise ValueError(f"unexpected PipeWire bridge version for {name}")
    source = (gst / "gstpipewiresrc.c").read_text()
    start = source.index("static const char * const transform_map[]")
    end = source.index("\n}", source.index("static const char *spa_transform_value_to_gst", start))
    (work / "transform.inc").write_text(source[start:end + 2] + "\n")
    (work / "config.h").write_text("/* unmodified, linear RGB SPA pods only */\n")
    flags = subprocess.check_output(["pkg-config", "--cflags", "--libs", "gstreamer-1.0",
                                     "gstreamer-video-1.0", "gstreamer-audio-1.0",
                                     "gstreamer-allocators-1.0"], text=True)
    exe = work / "test-gst"
    subprocess.run(["cc", "-std=gnu11", "-O2", "-UNDEBUG", "-I" + str(work), "-I" + str(gst),
                    "-I" + str(src / "spa/include"), HERE / "test-gst-bridge.c",
                    gst / "gstpipewireformat.c", "-o", exe, *shlex.split(flags)], check=True)
    return exe


def element(name):
    obj = Gst.ElementFactory.make(name)
    if not obj:
        raise RuntimeError(f"missing GStreamer plugin {name}")
    return obj


def pack(rgb, fmt):
    channels = {"R": rgb[:, :, 0], "G": rgb[:, :, 1], "B": rgb[:, :, 2],
                "A": np.full(rgb.shape[:2], 255, dtype=np.uint8),
                "x": np.full(rgb.shape[:2], 0, dtype=np.uint8)}
    return np.stack([channels[c] for c in fmt], axis=2).tobytes()


class CameraBin:
    def __init__(self, caps):
        # Equivalent to aperture/src/viewfinder.rs. Replace pipewiresrc with
        # appsrc, and the GTK paintable with a non-rendering tag observation pad.
        self.src = element("appsrc")
        self.src.props.is_live = True
        self.src.props.do_timestamp = True
        self.src.props.format = Gst.Format.TIME
        self.src.props.caps = caps
        filt = element("capsfilter")
        filt.props.caps = caps
        dec = element("decodebin3")
        identity = element("identity")
        dec.connect("pad-added", lambda d, pad: pad.link(identity.get_static_pad("sink")))
        source = Gst.Bin.new(None)
        for obj in (self.src, filt, dec, identity):
            source.add(obj)
        assert self.src.link(filt) and filt.link(dec)
        assert source.add_pad(Gst.GhostPad.new("src", identity.get_static_pad("src")))
        wrapper = element("wrappercamerabinsrc")
        wrapper.props.video_source = source
        sink = element("fakesink")
        sink.set_property("sync", False)
        sink.set_property("async", False)
        self.view = []
        sink.get_static_pad("sink").add_probe(Gst.PadProbeType.EVENT_DOWNSTREAM, self.on_event)
        self.camera = element("camerabin")
        self.camera.props.camera_source = wrapper
        self.camera.props.audio_source = element("fakesrc")
        self.camera.props.viewfinder_sink = sink
        self.camera.props.video_filter = element("videoconvert")
        self.camera.props.image_filter = element("videoconvert")
        self.camera.props.location = None
        self.camera.props.mode = 1
        self.bus = self.camera.get_bus()

    def on_event(self, pad, info):
        event = info.get_event()
        if event.type == Gst.EventType.TAG:
            found, tag = event.parse_tag().get_string(Gst.TAG_IMAGE_ORIENTATION)
            if found:
                self.view.append(tag)
        return Gst.PadProbeReturn.OK

    def capture(self, data, tag, model, path):
        # Orientation must survive from the source event itself, never inject
        # it into the JPEG writer or pre-rotate the test chart.
        self.view.clear()
        tags = Gst.TagList.new_empty()
        tags.add_value(Gst.TagMergeMode.REPLACE, Gst.TAG_IMAGE_ORIENTATION, tag)
        meta = Gst.TagList.new_empty()
        meta.add_value(Gst.TagMergeMode.REPLACE, Gst.TAG_APPLICATION_NAME, "org.gnome.Snapshot")
        meta.add_value(Gst.TagMergeMode.REPLACE, Gst.TAG_DEVICE_MODEL, model)
        self.camera.merge_tags(meta, Gst.TagMergeMode.REPLACE)
        self.camera.props.location = str(path)
        # pipewiresrc emits the new transform immediately before the first
        # buffer, including on a switch. Exercise sticky tags through decodebin3.
        sent = []

        def send_tag(pad, info):
            sent.append(pad.push_event(Gst.Event.new_tag(tags)))
            return Gst.PadProbeReturn.REMOVE

        self.src.get_static_pad("src").add_probe(Gst.PadProbeType.BUFFER, send_tag)
        for frame in range(120):
            if frame == 8:
                self.camera.emit("start-capture")
            buf = Gst.Buffer.new_wrapped(data)
            buf.duration = Gst.SECOND // 30
            assert self.src.emit("push-buffer", buf) == Gst.FlowReturn.OK
            msg = self.bus.timed_pop_filtered(Gst.SECOND // 30,
                                             Gst.MessageType.ERROR | Gst.MessageType.ELEMENT)
            if not msg:
                continue
            if msg.type == Gst.MessageType.ERROR:
                raise RuntimeError(msg.parse_error())
            if msg.get_structure().get_name() == "image-done":
                assert sent == [True] and self.view and self.view[-1] == tag and path.is_file()
                return
        raise TimeoutError("camerabin did not produce image-done")


def check(work, spa, emulator, env):
    if not __debug__:
        raise RuntimeError("desktop regression needs Python assertions")
    Gst.init(None)
    print("Host", Gst.version_string(), "with PipeWire 1.4.2 bridge and ARM64 Format pods")
    exe = bridge(spa, work)
    plugin = spa / "stage/opt/g9209-camera/lib/spa-0.2/libcamera/libspa-libcamera.so"
    subprocess.run([*emulator, spa / "test-spa", plugin, work], check=True, env=env, timeout=60)
    results = {}
    for idx, fmt in enumerate(LAYOUTS):
        text = subprocess.check_output([exe, work / f"format-{idx}.pod", work / "transforms"], text=True)
        raw, front, rear = text.splitlines()
        caps = Gst.Caps.from_string(raw)
        assert caps.get_structure(0).get_string("format") == fmt
        assert front == "rotate-270" and rear == "rotate-90"
        session = CameraBin(caps)
        try:
            assert session.camera.set_state(Gst.State.PLAYING) != Gst.StateChangeReturn.FAILURE
            for model, light in MODES:
                rgb, _ = load_photo(work / f"{model}-{light}.ppm")
                photo = work / f"{fmt}-{model}-{light}.jpg"
                is_front = model == "s5k4e6"
                session.capture(pack(rgb, fmt), front if is_front else rear, model, photo)
                with Image.open(photo) as image:
                    assert image.format == "JPEG" and image.size == (192, 128)
                pixels, info = load_photo(photo)
                assert info["exifOrientation"] == (8 if is_front else 6)
                assert info["displaySize"] == [128, 192]
                result = measure(pixels, REFERENCE)
                expected = ["BL", "TL", "TR", "BR"] if is_front else ["TR", "BR", "BL", "TL"]
                assert result["referenceCornersInPhoto"] == expected
                assert not result["mirrored"] and not result["ambiguousOrientation"]
                errors = result["deltaE00"]
                print(f"Host JPEG {fmt} {model} {light} EXIF {info['exifOrientation']} "
                      f"{info['inputProfile']}, DE00 {errors}")
                assert errors["mean"] < 2 and errors["max"] < 5
                results[fmt, model, light] = errors
        finally:
            session.camera.set_state(Gst.State.NULL)
    print(f"{len(results)} synthetic JPEG captures, unmirrored orientations, preview tags and sRGB defaults passed")
