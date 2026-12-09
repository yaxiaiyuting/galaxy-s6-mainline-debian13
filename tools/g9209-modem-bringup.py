#!/usr/bin/env python3
"""
SM-G9209 MDM9635 Mainline Bring-up & Runtime Companion Daemon (Stage 1 -> Stage 4)

Safety guarantee:
  - Strictly READ-ONLY on RADIO (/mnt/radio) and /dev/disk/by-partlabel/m9kefs1/2/3.
  - EFS sync sessions over HSIC 05c6:909e interface 3 (efs_hsic_bridge, Sahara mode=2)
    are saved exclusively to tmpfs (/run/g9209-modem/efs-sync/) and NEVER touch raw
    EFS/m9kefs partitions.

What this orchestrator does:
  Stage 1: Cold-boot MDM9635 GPIOs via libgpiod v2 (`gpioset`) and enumerate HSIC PBL 05c6:9008.
  Stage 2: Upload all 12 firmware/EFS images via `/usr/local/bin/g9209-sahara` (O_RDONLY).
  Stage 3: Wait for MDM2AP_STATUS=1, bind Exynos7420 PCIe0 (17cb:0300 -> MHI v1.0 Mission Mode),
           rebind HSIC EHCI in runtime mode + assert AP2MDM_HSIC_READY & AP2MDM_HOSTRDY -> 05c6:909e.
  Stage 4: Run continuous HSIC companion thread:
           - Interface 7 (ipc_bridge, EP 0x8a + GET_ENCAPSULATED_RESPONSE) & ifc 5/6 Int IN
             -> prevents MDM9635 hsu_al_ecm.c +21.6s QMI TX STALL crash.
           - Interface 3 (efs_hsic_bridge, EP 0x84/0x04) Sahara mode=2/mode=0 handler
             -> prevents MDM9635 remotefs_qmi_server.c +120s EFS sync crash.
           - Brings up mhi_hwip0 and transitions QMI DMS operating mode to 'online'.
           - Continuously monitors MDM2AP_STATUS / MDM2AP_ERRFATAL for systemd supervision.
"""

import argparse
import ctypes
import fcntl
import glob
import os
import re
import signal
import socket
import struct
import subprocess
import sys
import threading
import time

# Exact SM-G9209 (stock4.dts) MDM9635 GPIO mapping
OUT_PINS = {
    "AP2MDM_STATUS":     ("gpf0", 4),
    "AP2MDM_SOFT_RESET": ("gpf5", 0),
    "AP2MDM_ERRFATAL":   ("gpa3", 4),
    "AP2MDM_HSIC_READY": ("gpf2", 3),
    "AP2MDM_HOSTRDY":    ("gpf3", 3),
    "AP2MDM_VDDMIN":     ("gpf2", 1),
    "MHI_DEVICE_WAKE":   ("gpf4", 2),
}

IN_PINS = {
    "MDM2AP_STATUS":     ("gpa1", 0),
    "MDM2AP_ERRFATAL":   ("gpa3", 0),
    "MDM2AP_PBLRDY":     ("gpf2", 2),
    "MDM2AP_DEVICERDY":  ("gpa1", 1),
    "MDM2AP_HOSTWAKE":   ("gpa3", 1),
    "MDM2AP_VDDMIN":     ("gpf2", 0),
    "PCIE_CP2AP_WAKE":   ("gpa3", 2),
}

EHCI_DEV = "15510000.usb"
EHCI_DRV = "/sys/bus/platform/drivers/exynos-ehci"
PCIE0_DEV = "155c0000.pcie"
PCIE_DRV = "/sys/bus/platform/drivers/exynos7420-pcie"
PCIE0_PARAM = "/sys/module/pci_exynos7420/parameters/modem_pcie_enable"
SAHARA_BIN = "/usr/local/bin/g9209-sahara"
COMPANION_BIN = "/usr/local/bin/g9209-hsic-companion"
EFS_RAM_DIR = "/run/g9209-modem/efs-sync"

# Linux usbfs ioctls (arm64)
USBDEVFS_CONTROL = 0xC0185500
USBDEVFS_BULK = 0xC0185502
USBDEVFS_CLAIMINTERFACE = 0x8004550F
USBDEVFS_IOCTL = 0xC0105512
USBDEVFS_DISCONNECT = 0x5516


class UsbCtrl(ctypes.Structure):
    _fields_ = [
        ("bRequestType", ctypes.c_uint8),
        ("bRequest", ctypes.c_uint8),
        ("wValue", ctypes.c_uint16),
        ("wIndex", ctypes.c_uint16),
        ("wLength", ctypes.c_uint16),
        ("timeout", ctypes.c_uint32),
        ("data", ctypes.c_void_p),
    ]


class UsbBulk(ctypes.Structure):
    _fields_ = [
        ("ep", ctypes.c_uint),
        ("len", ctypes.c_uint),
        ("timeout", ctypes.c_uint),
        ("data", ctypes.c_void_p),
    ]


class UsbIoctl(ctypes.Structure):
    _fields_ = [
        ("ifno", ctypes.c_int),
        ("ioctl_code", ctypes.c_int),
        ("data", ctypes.c_void_p),
    ]


def log(msg: str) -> None:
    ts = time.strftime("%H:%M:%S")
    print(f"[{ts}] {msg}", flush=True)


def sd_notify(state: str) -> None:
    addr = os.environ.get("NOTIFY_SOCKET")
    if not addr:
        return
    if addr.startswith("@"):
        addr = "\0" + addr[1:]
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as s:
            s.sendto(state.encode(), addr)
    except OSError:
        pass


def detect_chips() -> dict:
    out = subprocess.check_output(["gpiodetect"], text=True)
    chips = {}
    for line in out.splitlines():
        m = re.match(r"^(gpiochip\d+)\s+\[([^\]]+)\]", line.strip())
        if m:
            chips[m.group(2)] = m.group(1)
    return chips


class GpioController:
    def __init__(self):
        self.chips = detect_chips()
        self.procs = {}

    def _chip(self, bank: str) -> str:
        if bank not in self.chips:
            raise RuntimeError(f"GPIO bank '{bank}' not found in gpiodetect")
        return self.chips[bank]

    def set(self, name: str, val: int) -> None:
        bank, offset = OUT_PINS[name]
        chip = self._chip(bank)
        old = self.procs.get(name)
        if old is not None and old.poll() is None:
            old.terminate()
            try:
                old.wait(timeout=1.0)
            except subprocess.TimeoutExpired:
                old.kill()
                old.wait()
        p = subprocess.Popen(
            ["gpioset", "-c", chip, "-C", f"mdm-{name.lower()}", f"{offset}={val}"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
        )
        time.sleep(0.015)
        if p.poll() is not None:
            err = p.stderr.read().decode(errors="replace").strip()
            raise RuntimeError(f"gpioset {name} ({chip}:{offset}={val}) failed: {err}")
        self.procs[name] = p

    def get(self, name: str) -> int:
        bank, offset = IN_PINS[name]
        chip = self._chip(bank)
        out = subprocess.check_output(
            ["gpioget", "-c", chip, "--numeric", str(offset)], text=True
        ).strip()
        return int(out)

    def dump_inputs(self) -> dict:
        return {k: self.get(k) for k in IN_PINS}

    def close_all(self) -> None:
        for _, p in list(self.procs.items()):
            if p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=1.0)
                except subprocess.TimeoutExpired:
                    p.kill()
        self.procs.clear()


def write_sysfs(path: str, val: str, ignore_err: bool = False) -> bool:
    try:
        with open(path, "w") as f:
            f.write(val)
        return True
    except OSError as e:
        if not ignore_err:
            log(f"WARN: write '{val.strip()}' -> {path} failed: {e}")
        return False


def rebind_ehci(wait_ms: int = 10) -> None:
    if os.path.exists(os.path.join(EHCI_DRV, EHCI_DEV)):
        write_sysfs(os.path.join(EHCI_DRV, "unbind"), EHCI_DEV)
        time.sleep(wait_ms / 1000.0)
    write_sysfs(os.path.join(EHCI_DRV, "bind"), EHCI_DEV)


def find_usb_dev(vid: str, pid: str):
    for d in glob.glob("/sys/bus/usb/devices/*"):
        vp = os.path.join(d, "idVendor")
        pp = os.path.join(d, "idProduct")
        if not (os.path.exists(vp) and os.path.exists(pp)):
            continue
        try:
            v = open(vp).read().strip().lower()
            p = open(pp).read().strip().lower()
            if v == vid.lower() and p == pid.lower():
                busnum = int(open(os.path.join(d, "busnum")).read().strip())
                devnum = int(open(os.path.join(d, "devnum")).read().strip())
                return d, f"/dev/bus/usb/{busnum:03d}/{devnum:03d}"
        except OSError:
            continue
    return None, None


def mount_radio_ro() -> None:
    os.makedirs("/mnt/radio", exist_ok=True)
    if os.path.exists("/mnt/radio/image/sbl1.mbn"):
        return
    subprocess.check_call(
        ["mount", "-o", "ro", "/dev/disk/by-partlabel/RADIO", "/mnt/radio"]
    )
    log("Mounted RADIO read-only at /mnt/radio")


class HsicCompanion(threading.Thread):
    """
    Services 05c6:909e HSIC runtime interfaces continuously:
      - ifc 7 (ipc_bridge, EP 0x8a + GET_ENCAPSULATED_RESPONSE) + ifc 5/6 Int IN
        -> prevents hsu_al_ecm.c 20s QMI TX STALL crash.
      - ifc 3 (efs_hsic_bridge, EP 0x84/0x04) Sahara mode=2/mode=0
        -> prevents remotefs_qmi_server.c 120s EFS sync crash (RAM-only storage).
    """

    EFS_READ_MAP = {
        16: ("m9kefs1", "/dev/disk/by-partlabel/m9kefs1"),
        17: ("m9kefs2", "/dev/disk/by-partlabel/m9kefs2"),
        20: ("m9kefs3", "/dev/disk/by-partlabel/m9kefs3"),
    }

    def __init__(self, usbfs_path: str, stop_evt: threading.Event):
        super().__init__(daemon=True, name="hsic-companion")
        self.usbfs_path = usbfs_path
        self.stop_evt = stop_evt
        self.ipc_count = 0
        self.efs_sync_count = 0

    @staticmethod
    def _get_encap(fd: int, ifc: int) -> bytes:
        buf = ctypes.create_string_buffer(4096)
        c = UsbCtrl(0xA1, 0x01, 0, ifc, 4096, 500, ctypes.addressof(buf))
        n = fcntl.ioctl(fd, USBDEVFS_CONTROL, c)
        return buf.raw[:n]

    @staticmethod
    def _bulk_rx(fd: int, ep: int, sz: int, to: int = 50) -> bytes:
        buf = ctypes.create_string_buffer(sz)
        n = fcntl.ioctl(fd, USBDEVFS_BULK, UsbBulk(ep, sz, to, ctypes.addressof(buf)))
        return buf.raw[:n]

    @staticmethod
    def _bulk_tx(fd: int, ep: int, data: bytes, to: int = 3000) -> int:
        buf = ctypes.create_string_buffer(data, len(data))
        return fcntl.ioctl(fd, USBDEVFS_BULK, UsbBulk(ep, len(data), to, ctypes.addressof(buf)))

    def _handle_efs_sahara(self, fd: int, first_pkt: bytes) -> None:
        os.makedirs(EFS_RAM_DIR, exist_ok=True)
        raw = first_pkt
        img_cache = {}
        while not self.stop_evt.is_set():
            if len(raw) < 8:
                break
            cmd, length = struct.unpack_from("<2I", raw, 0)
            if cmd == 1:  # SAHARA_HELLO_ID
                ver, vmin, _maxpkt, mode = struct.unpack_from("<4I", raw, 8)
                log(f"[efs-sahara] RX HELLO ver={ver} mode={mode}")
                self._bulk_tx(fd, 0x04, struct.pack("<12I", 2, 48, 2, 1, 0, mode, 0, 0, 0, 0, 0, 0))
            elif cmd == 3:  # SAHARA_READ_DATA_ID (read-only serve from RAM copy or partition)
                img_id, off, sz = struct.unpack_from("<3I", raw, 8)
                if img_id not in img_cache:
                    name, part = self.EFS_READ_MAP.get(img_id, (None, None))
                    if name is None:
                        log(f"[efs-sahara] WARN: unknown read img_id={img_id}")
                        break
                    ram_path = os.path.join(EFS_RAM_DIR, name)
                    src = ram_path if os.path.exists(ram_path) else part
                    with open(src, "rb") as f:
                        img_cache[img_id] = f.read()
                    log(f"[efs-sahara] Serving img_id={img_id} from {src} (read-only)")
                blob = img_cache[img_id]
                self._bulk_tx(fd, 0x04, blob[off:off + sz])
            elif cmd == 4:  # SAHARA_END_IMAGE_TX_ID
                self._bulk_tx(fd, 0x04, struct.pack("<2I", 5, 8))  # SAHARA_DONE_ID
            elif cmd == 6:  # SAHARA_DONE_RESP_ID
                log("[efs-sahara] RX DONE_RESP -> EFS read complete")
                break
            elif cmd == 9:  # SAHARA_MEMORY_DEBUG_ID (32-bit EFS write sync -> RAM only!)
                addr, sz = struct.unpack_from("<2I", raw, 8)
                self._bulk_tx(fd, 0x04, struct.pack("<4I", 10, 16, addr, sz))
                tbl = b""
                while len(tbl) < sz:
                    tbl += self._bulk_rx(fd, 0x84, min(16384, sz - len(tbl)), 3000)
                for off in range(0, len(tbl) - 51, 52):
                    _sp, mb, ln = struct.unpack_from("<3I", tbl, off)
                    fn = tbl[off + 32:off + 52].split(b"\x00")[0].decode(errors="replace")
                    safe_name = os.path.basename(fn or "efs.bin")
                    out_path = os.path.join(EFS_RAM_DIR, safe_name)
                    got = 0
                    with open(out_path + ".tmp", "wb") as f:
                        while got < ln:
                            chunk = min(65536, ln - got)
                            self._bulk_tx(fd, 0x04, struct.pack("<4I", 10, 16, mb + got, chunk))
                            rem = chunk
                            while rem > 0:
                                d = self._bulk_rx(fd, 0x84, min(16384, rem), 3000)
                                f.write(d)
                                rem -= len(d)
                            got += chunk
                    os.replace(out_path + ".tmp", out_path)
                    log(f"[efs-sahara] Synced {safe_name} ({got} B) -> {out_path} (RAM-only)")
                # Close Sahara EFS sync session cleanly via SAHARA_RESET_REQ (7)
                self._bulk_tx(fd, 0x04, struct.pack("<2I", 7, 8))
            elif cmd == 8:  # SAHARA_RESET_RESP_ID
                self.efs_sync_count += 1
                log(f"[efs-sahara] RX RESET_RESP -> EFS sync #{self.efs_sync_count} complete")
                break
            else:
                log(f"[efs-sahara] WARN: unexpected cmd={cmd} len={length}")
                break
            try:
                raw = self._bulk_rx(fd, 0x84, 4096, 3000)
            except OSError:
                break

    def run(self) -> None:
        fd = None
        try:
            fd = os.open(self.usbfs_path, os.O_RDWR)
            for ifc in (3, 5, 6, 7):
                try:
                    fcntl.ioctl(fd, USBDEVFS_IOCTL, UsbIoctl(ifc, USBDEVFS_DISCONNECT, None))
                except OSError:
                    pass
                try:
                    fcntl.ioctl(fd, USBDEVFS_CLAIMINTERFACE, ctypes.c_int(ifc))
                except OSError as e:
                    log(f"[hsic-companion] WARN: claim ifc {ifc} failed: {e}")
            log(f"[hsic-companion] Active on {self.usbfs_path} (ifc 3 efs_sync + ifc 5/6/7 ipc_bridge)")
            while not self.stop_evt.is_set():
                for ifc, ep in ((7, 0x8A), (5, 0x86), (6, 0x88)):
                    try:
                        ntf = self._bulk_rx(fd, ep, 64, 40)
                        if ntf and len(ntf) >= 2 and ntf[1] == 0x01:
                            resp = self._get_encap(fd, ifc)
                            self.ipc_count += 1
                            log(f"[hsic-companion] Drained ifc {ifc} RESPONSE_AVAILABLE ({len(resp)} B, total={self.ipc_count})")
                    except OSError as e:
                        if e.errno in (19, 108, 71):  # ENODEV / ESHUTDOWN / EPROTO
                            log(f"[hsic-companion] USB device lost (errno={e.errno}), stopping")
                            return
                try:
                    pkt = self._bulk_rx(fd, 0x84, 4096, 40)
                    if pkt:
                        self._handle_efs_sahara(fd, pkt)
                except OSError as e:
                    if e.errno in (19, 108, 71):
                        log(f"[hsic-companion] USB device lost on EFS ep (errno={e.errno}), stopping")
                        return
        except Exception as e:
            log(f"[hsic-companion] ERROR: {e}")
        finally:
            if fd is not None:
                try:
                    os.close(fd)
                except OSError:
                    pass


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--stage", choices=["status", "poweron", "sahara", "full"], default="full")
    ap.add_argument("--hard-reset", action="store_true", help="Hold AP2MDM_SOFT_RESET low 450ms first")
    ap.add_argument("--hold-secs", type=int, default=0, help="Hold & supervise seconds (0=forever/daemon)")
    ap.add_argument("--no-online", action="store_true", help="Skip initial qmicli --dms-set-operating-mode=online")
    args = ap.parse_args()

    gpio = GpioController()

    if args.stage == "status":
        log(f"MDM inputs: {gpio.dump_inputs()}")
        return 0

    stop_evt = threading.Event()
    companion = None
    companion_proc = None

    def _sig_handler(signum, _frame):
        log(f"Received signal {signum}, shutting down cleanly...")
        stop_evt.set()
        if companion_proc is not None and companion_proc.poll() is None:
            try:
                companion_proc.terminate()
            except OSError:
                pass

    signal.signal(signal.SIGINT, _sig_handler)
    signal.signal(signal.SIGTERM, _sig_handler)

    try:
        log(f"Initial MDM inputs: {gpio.dump_inputs()}")

        # Ensure required kernel modules are loaded
        for mod in ("phy-exynos7420-hsic", "mhi_pci_generic", "mhi_wwan_ctrl", "mhi_net"):
            subprocess.run(["modprobe", mod], check=False)

        # Cleanly unbind stale PCIe0 / EHCI instances
        if os.path.exists(os.path.join(PCIE_DRV, PCIE0_DEV)):
            log("Unbinding stale PCIe0...")
            write_sysfs(os.path.join(PCIE_DRV, "unbind"), PCIE0_DEV)
        if os.path.exists(os.path.join(EHCI_DRV, EHCI_DEV)):
            log("Unbinding HSIC EHCI before cold boot...")
            write_sysfs(os.path.join(EHCI_DRV, "unbind"), EHCI_DEV)

        # Stage 1: Exact esoc-mdm-4x.c cold boot GPIO sequence
        log("Stage 1: Setting initial MDM9635 control GPIOs...")
        gpio.set("AP2MDM_ERRFATAL", 0)
        gpio.set("AP2MDM_HSIC_READY", 0)
        gpio.set("AP2MDM_VDDMIN", 0)
        gpio.set("AP2MDM_HOSTRDY", 0)
        gpio.set("MHI_DEVICE_WAKE", 1)
        gpio.set("AP2MDM_STATUS", 0)

        reset_ms = 450 if args.hard_reset else 50
        log(f"Pulsing AP2MDM_SOFT_RESET LOW for {reset_ms}ms then HIGH...")
        gpio.set("AP2MDM_SOFT_RESET", 0)
        time.sleep(reset_ms / 1000.0)
        gpio.set("AP2MDM_SOFT_RESET", 1)
        time.sleep(0.050)
        gpio.set("AP2MDM_STATUS", 1)

        log("Waiting for MDM2AP_PBLRDY (gpf2-2) == 1...")
        pblrdy = 0
        for _ in range(100):
            pblrdy = gpio.get("MDM2AP_PBLRDY")
            if pblrdy == 1:
                break
            time.sleep(0.05)
        log(f"MDM2AP_PBLRDY={pblrdy}, inputs={gpio.dump_inputs()}")
        time.sleep(0.200)

        log("Binding HSIC EHCI (15510000.usb)...")
        write_sysfs(os.path.join(EHCI_DRV, "bind"), EHCI_DEV)

        usbfs = None
        for _ in range(60):
            sysd, usbfs = find_usb_dev("05c6", "9008")
            if usbfs:
                log(f"Stage 1 SUCCESS: Found Qualcomm PBL 05c6:9008 at {sysd} ({usbfs})")
                break
            time.sleep(0.25)
        if not usbfs:
            log(f"ERROR: 05c6:9008 did not enumerate! Inputs={gpio.dump_inputs()}")
            return 1
        if args.stage == "poweron":
            return 0

        # Stage 2: Sahara v2 firmware upload (strictly O_RDONLY)
        mount_radio_ro()
        log(f"Stage 2: Running {SAHARA_BIN} {usbfs} ...")
        rc = subprocess.run([SAHARA_BIN, usbfs]).returncode
        log(f"g9209-sahara exited with rc={rc}")
        if rc != 0:
            log(f"Sahara failed! Inputs={gpio.dump_inputs()}")
            return rc
        if args.stage == "sahara":
            return 0

        # Stage 3: Wait for MDM2AP_STATUS=1, bring up PCIe0 + MHI + HSIC 05c6:909e
        log("Stage 3: Polling MDM2AP_STATUS (gpa1-0) == 1 ...")
        t_wait = time.monotonic()
        while time.monotonic() - t_wait < 60.0:
            if gpio.get("MDM2AP_STATUS") == 1:
                break
            time.sleep(0.02)
        else:
            log(f"ERROR: MDM2AP_STATUS never went HIGH! Inputs={gpio.dump_inputs()}")
            return 1

        t_ready = time.monotonic()
        log(f"MDM2AP_STATUS=1 (AMSS booted in {t_ready - t_wait:.2f}s)")

        write_sysfs(PCIE0_PARAM, "1\n")
        ok = write_sysfs(os.path.join(PCIE_DRV, "bind"), PCIE0_DEV)
        log(f"PCIe0 bind ok={ok} (+{time.monotonic() - t_ready:.2f}s)")

        rebind_ehci(10)
        gpio.set("AP2MDM_HSIC_READY", 0)
        time.sleep(0.015)
        gpio.set("AP2MDM_HSIC_READY", 1)
        gpio.set("AP2MDM_HOSTRDY", 1)

        # Wait for BOTH /dev/wwan0qmi0 AND HSIC 05c6:909e
        u909e = None
        for _ in range(100):
            _, u909e = find_usb_dev("05c6", "909e")
            if os.path.exists("/dev/wwan0qmi0") and u909e:
                break
            time.sleep(0.1)
        if not os.path.exists("/dev/wwan0qmi0") or not u909e:
            log(f"ERROR: MHI/HSIC runtime devices missing (wwan0qmi0={os.path.exists('/dev/wwan0qmi0')}, 909e={u909e})")
            return 1

        # Stage 4: Launch zero-CPU event-driven C companion (async URBs + GPIO v2 IRQ)
        # Fallback to Python HsicCompanion thread if C binary is unavailable.
        use_c_companion = os.path.exists(COMPANION_BIN) and os.access(COMPANION_BIN, os.X_OK)
        if use_c_companion:
            st_bank, st_off = IN_PINS["MDM2AP_STATUS"]
            ef_bank, ef_off = IN_PINS["MDM2AP_ERRFATAL"]
            st_chip = "/dev/" + gpio._chip(st_bank)
            ef_chip = "/dev/" + gpio._chip(ef_bank)
            companion_proc = subprocess.Popen(
                [COMPANION_BIN, u909e, st_chip, str(st_off), ef_chip, str(ef_off)]
            )
            time.sleep(0.4)
            if companion_proc.poll() is not None:
                log(f"ERROR: {COMPANION_BIN} exited prematurely with rc={companion_proc.returncode}")
                return 1
        else:
            companion = HsicCompanion(u909e, stop_evt)
            companion.start()
            time.sleep(0.5)

        # Bring up IPA hardware data interface mhi_hwip0
        if os.path.exists("/sys/class/net/mhi_hwip0"):
            subprocess.run(["ip", "link", "set", "mhi_hwip0", "up"], check=False)
            log("Brought up mhi_hwip0 (MHI IP_HW0 ch 100/101)")

        # Transition DMS from initial 'shutting-down' to 'online' using qmi-proxy (-p)
        if not args.no_online:
            r = subprocess.run(
                ["timeout", "6", "qmicli", "-d", "/dev/wwan0qmi0", "-p", "--dms-set-operating-mode=online"],
                capture_output=True,
                text=True,
            )
            log(f"QMI DMS online rc={r.returncode}: {r.stdout.strip()} {r.stderr.strip()}")

        log(f"*** Stage 1-4 COMPLETE (+{time.monotonic() - t_ready:.2f}s): MDM9635 online & supervised! ***")
        sd_notify("READY=1\nSTATUS=MDM9635 online (PCIe MHI + zero-CPU HSIC/IRQ companion)")

        # Supervision wait: pure blocking waitpid (zero periodic wakeups, 0.0% CPU)
        end_time = None if args.hold_secs == 0 else (time.monotonic() + args.hold_secs)
        if companion_proc is not None:
            if end_time is not None:
                rem = max(0.0, end_time - time.monotonic())
                try:
                    rc = companion_proc.wait(timeout=rem)
                except subprocess.TimeoutExpired:
                    return 0
            else:
                rc = companion_proc.wait()
            if stop_evt.is_set():
                return 0
            log(f"Companion exited with rc={rc}; triggering supervisor restart")
            return rc if rc != 0 else 2

        last_log = 0.0
        while not stop_evt.is_set() and (end_time is None or time.monotonic() < end_time):
            st = gpio.get("MDM2AP_STATUS")
            ef = gpio.get("MDM2AP_ERRFATAL")
            if ef == 1 or st == 0:
                log(f"FATAL: Modem crashed/reset (STATUS={st}, ERRFATAL={ef})! Exiting for systemd restart.")
                return 2
            now = time.monotonic()
            if now - last_log >= 60.0:
                dr = gpio.get("MDM2AP_DEVICERDY")
                log(
                    f"[+{now - t_ready:6.1f}s] Healthy: STATUS={st} ERRFATAL={ef} DEVRDY={dr} "
                    f"ipc_drained={companion.ipc_count} efs_syncs={companion.efs_sync_count}"
                )
                last_log = now
            stop_evt.wait(0.5)

        return 0
    finally:
        stop_evt.set()
        if companion_proc is not None and companion_proc.poll() is None:
            companion_proc.terminate()
            try:
                companion_proc.wait(timeout=2.0)
            except subprocess.TimeoutExpired:
                companion_proc.kill()
        if companion is not None:
            companion.join(timeout=2.0)
        gpio.close_all()


if __name__ == "__main__":
    sys.exit(main())
