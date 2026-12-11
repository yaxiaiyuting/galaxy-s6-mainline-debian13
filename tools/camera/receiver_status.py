"""Read a single matching SM-G9209 receiver. No image access or power transitions."""
from pathlib import Path


def counters(side, root=Path("/sys/class/video4linux"), *, running=True, minimum=0):
    paths = [p.parent for p in root.glob("video*/g9209_side") if p.read_text().strip() == side]
    if len(paths) != 1:
        raise ValueError("need one matching candidate receiver with frame counters")
    node = paths[0]
    values = list(map(int, (node / "g9209_frame_counts").read_text().split()))
    if len(values) != 5 or min(values) < 0:
        raise ValueError("invalid receiver counters")
    session, done, discarded, errors, lost = values
    if bool(session) != running or done < minimum or lost or errors:
        raise ValueError("wrong receiver state, too few completions, lost sync or CSI errors")
    status = int((node / "g9209_last_stop_status").read_text())
    if status:
        raise ValueError(f"receiver shutdown error {status}, check kernel messages")
    return session, done, discarded
