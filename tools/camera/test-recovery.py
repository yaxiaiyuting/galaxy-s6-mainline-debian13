#!/usr/bin/env python3
"""Test the remote pstore reader with bounded raw-DEFLATE fixtures."""
import hashlib
from pathlib import Path
import subprocess
import sys
import tempfile
import zlib


def encode(payload):
    compressor = zlib.compressobj(wbits=-zlib.MAX_WBITS)
    return compressor.compress(payload) + compressor.flush()


script = Path(__file__).with_name("recovery-status.sh").read_text()
reader = script.split("<<'PSTORE'", 1)[1].split("\nPSTORE\n", 1)[0].split("\n", 1)[1]
pattern = script.split("pattern='", 1)[1].split("'", 1)[0]
with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    sub = root / "boot" / "20261211" / "entry"
    sub.mkdir(parents=True)
    msg = (b"g9209-rear-probe: checking M4S4\nCall trace:\n  start_capture+0x1a/0x3b [probe]\n"
           b"unrelated session text\nwatchdog: stalled\x1b[2J\n")
    data = encode(msg) + b"\nECC: No errors detected\n"
    (root / "dmesg-ramoops-0.enc.z").write_bytes(data)
    (root / "dmesg-ramoops-1.enc.z").write_bytes(encode(b"panic: lost")[:-1])
    (root / "dmesg-ramoops-2.enc.z").write_bytes(encode(b"panic: bogus") + b"bogus")
    (root / "dmesg-ramoops-3.enc.z").write_bytes(encode(b"z" * (2 * 1024 * 1024 + 1)))
    (root / "console-ramoops-0").write_text("CSI unrelated\nFLITE sequence error\n")
    (sub / "dmesg.txt").write_text("UVLO detected\n")
    (root / "pmsg-ramoops-0").write_text("panic: private message\n")
    (root / "console-link").symlink_to("pmsg-ramoops-0")
    before = {p: p.read_bytes() for p in root.rglob("*") if p.is_file()}
    run = subprocess.run([sys.executable, "-I", "-B", "-", pattern, root], input=reader,
                         text=True, capture_output=True, timeout=5, check=True)
    assert not run.stderr, run.stderr
    for part in ("FLITE sequence", "UVLO", "start_capture+0x1a", "watchdog: stalled", "M4S4",
                 hashlib.sha256(data).hexdigest(), "truncated DEFLATE", "unknown trailer", "exceeds 2 MiB"):
        assert part in run.stdout, run.stdout
    for part in ("private message", "unrelated", "panic: bogus", "panic: lost", "pmsg-", "console-link", "\x1b"):
        assert part not in run.stdout, run.stdout
    assert before == {p: p.read_bytes() for p in root.rglob("*") if p.is_file()}
print("Recovery reader: raw DEFLATE, ECC, nested records, traces, filters, symlinks, bounds and no writes passed")
