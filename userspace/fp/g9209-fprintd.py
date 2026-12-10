#!/usr/bin/env python3
"""
g9209-fprintd: Standard net.reactivated.Fprint D-Bus daemon for Samsung Galaxy S6
(SM-G9209 / Exynos 7420) Validity VFS7xxx TrustZone BAuth fingerprint sensor.

Implements fprintd 1.94.5 D-Bus interfaces:
  - net.reactivated.Fprint.Manager  at /net/reactivated/Fprint/Manager
  - net.reactivated.Fprint.Device   at /net/reactivated/Fprint/Device/0
  - org.freedesktop.DBus.Properties on Device/0

Compatible with GNOME 48 Settings (Users -> Fingerprint Login), fprintd-enroll,
fprintd-verify, fprintd-list, fprintd-delete, pam_fprintd, and g9209-fp-gui.
"""

import json
import os
import pwd
import signal
import subprocess
import sys

import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib

BUS_NAME = "net.reactivated.Fprint"
MGR_PATH = "/net/reactivated/Fprint/Manager"
DEV_PATH = "/net/reactivated/Fprint/Device/0"
MGR_IFACE = "net.reactivated.Fprint.Manager"
DEV_IFACE = "net.reactivated.Fprint.Device"
PROPS_IFACE = "org.freedesktop.DBus.Properties"

STORE_DIR = "/var/lib/g9209-fp"
MAP_FILE = os.path.join(STORE_DIR, "fprintd_map.json")
CLI_BIN = "/usr/local/bin/g9209-fp-cli"

MAX_SLOTS = 4
ENROLL_STAGES = 10

VALID_FINGERS = {
    "left-thumb",
    "left-index-finger",
    "left-middle-finger",
    "left-ring-finger",
    "left-little-finger",
    "right-thumb",
    "right-index-finger",
    "right-middle-finger",
    "right-ring-finger",
    "right-little-finger",
}


class FprintError(dbus.DBusException):
    def __init__(self, name, msg):
        self._dbus_error_name = f"net.reactivated.Fprint.Error.{name}"
        super().__init__(msg)


def log(msg):
    sys.stderr.write(f"g9209-fprintd: {msg}\n")
    sys.stderr.flush()


class PrintStore:
    """Persists username -> {finger_name: slot (1..4)} aligned with template_<user>_<slot>.dat."""

    def __init__(self, store_dir=STORE_DIR):
        self.store_dir = store_dir
        os.makedirs(self.store_dir, mode=0o700, exist_ok=True)
        self.data = self._load()

    def _load(self):
        try:
            with open(MAP_FILE, "r", encoding="utf-8") as f:
                raw = json.load(f)
                if isinstance(raw, dict):
                    return raw
        except FileNotFoundError:
            pass
        except Exception as e:
            log(f"map load warning: {e}")
        return {}

    def _save(self):
        tmp = MAP_FILE + ".tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(self.data, f, indent=2, sort_keys=True)
        os.chmod(tmp, 0o600)
        os.replace(tmp, MAP_FILE)

    def _tmpl_path(self, username, slot):
        return os.path.join(self.store_dir, f"template_{username}_{slot}.dat")

    def _prune(self, username):
        user_map = self.data.get(username, {})
        cleaned = {}
        for finger, slot in user_map.items():
            if os.path.isfile(self._tmpl_path(username, slot)):
                cleaned[finger] = int(slot)
        if cleaned != user_map:
            if cleaned:
                self.data[username] = cleaned
            else:
                self.data.pop(username, None)
            self._save()
        return cleaned

    def list_fingers(self, username):
        return list(self._prune(username).keys())

    def get_slot(self, username, finger_name):
        return self._prune(username).get(finger_name)

    def finger_for_slot(self, username, slot):
        for finger, s in self._prune(username).items():
            if int(s) == int(slot):
                return finger
        return None

    def allocate_slot(self, username, finger_name):
        user_map = self._prune(username)
        if finger_name in user_map:
            return user_map[finger_name]
        used = set(user_map.values())
        for slot in range(1, MAX_SLOTS + 1):
            if slot not in used:
                return slot
        return None

    def record_enrolled(self, username, finger_name, slot):
        user_map = self._prune(username)
        user_map[finger_name] = int(slot)
        self.data[username] = user_map
        self._save()

    def delete_finger(self, username, finger_name):
        user_map = self._prune(username)
        slot = user_map.pop(finger_name, None)
        if slot is None:
            return False
        p = self._tmpl_path(username, slot)
        try:
            os.remove(p)
        except FileNotFoundError:
            pass
        if user_map:
            self.data[username] = user_map
        else:
            self.data.pop(username, None)
        self._save()
        return True

    def delete_all(self, username):
        user_map = self._prune(username)
        for slot in range(1, MAX_SLOTS + 1):
            p = self._tmpl_path(username, slot)
            try:
                os.remove(p)
            except FileNotFoundError:
                pass
        secauth = os.path.join(self.store_dir, f"secauth_{username}.dat")
        try:
            os.remove(secauth)
        except FileNotFoundError:
            pass
        self.data.pop(username, None)
        self._save()
        return bool(user_map)


class FprintDevice(dbus.service.Object):
    def __init__(self, bus, store):
        super().__init__(bus, DEV_PATH)
        self.bus = bus
        self.store = store
        self.dbus_iface = dbus.Interface(
            bus.get_object("org.freedesktop.DBus", "/org/freedesktop/DBus"),
            "org.freedesktop.DBus",
        )

        self.claimed_by = None       # D-Bus unique sender name
        self.claimed_user = None     # Linux username
        self.action = None           # None | "enroll" | "verify"
        self.action_finger = None
        self.action_slot = None
        self.worker = None
        self.io_watch_id = None
        self.stop_requested = False

        self.finger_present = False
        self.finger_needed = False
        self.last_pct = 0
        self.emitted_stages = 0

        # Auto-release if claiming client disconnects from D-Bus
        bus.add_signal_receiver(
            self._on_name_owner_changed,
            signal_name="NameOwnerChanged",
            dbus_interface="org.freedesktop.DBus",
            path="/org/freedesktop/DBus",
        )

    def _resolve_username(self, username, sender):
        if username:
            return str(username)
        uid = int(self.dbus_iface.GetConnectionUnixUser(sender))
        return pwd.getpwuid(uid).pw_name

    def _on_name_owner_changed(self, name, old_owner, new_owner):
        if self.claimed_by and name == self.claimed_by and not new_owner:
            log(f"client {name} vanished; auto-releasing device")
            self._stop_worker(wait=False)
            self._set_finger_state(present=False, needed=False)
            self.claimed_by = None
            self.claimed_user = None
            self._emit_prop_changed({"num-enroll-stages": dbus.Int32(-1)})

    def _set_finger_state(self, present=None, needed=None):
        changed = {}
        if present is not None and self.finger_present != present:
            self.finger_present = present
            changed["finger-present"] = dbus.Boolean(present)
        if needed is not None and self.finger_needed != needed:
            self.finger_needed = needed
            changed["finger-needed"] = dbus.Boolean(needed)
        if changed:
            self._emit_prop_changed(changed)

    def _emit_prop_changed(self, changed_dict):
        self.PropertiesChanged(DEV_IFACE, dbus.Dictionary(changed_dict, signature="sv"), dbus.Array([], signature="s"))

    def _require_claim(self, sender):
        if not self.claimed_by:
            raise FprintError("ClaimDevice", "Device was not claimed before use")
        if self.claimed_by != sender:
            raise FprintError("AlreadyInUse", "Device is claimed by another client")

    def _stop_worker(self, wait=True):
        self.stop_requested = True
        if self.io_watch_id is not None:
            GLib.source_remove(self.io_watch_id)
            self.io_watch_id = None
        proc = self.worker
        self.worker = None
        if proc is not None:
            if proc.poll() is None:
                try:
                    proc.send_signal(signal.SIGINT)
                except ProcessLookupError:
                    pass
                if wait:
                    try:
                        proc.wait(timeout=2.0)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        proc.wait(timeout=1.0)
            if proc.stdout:
                try:
                    proc.stdout.close()
                except Exception:
                    pass
        self.action = None
        self.action_finger = None
        self.action_slot = None
        self._set_finger_state(present=False, needed=False)

    def _spawn_worker(self, args):
        env = os.environ.copy()
        env["LD_LIBRARY_PATH"] = "/usr/local/lib"
        cmd = [CLI_BIN, "-m", "-d", self.store.store_dir, "-u", self.claimed_user] + args
        log(f"spawn: {' '.join(cmd)}")
        self.stop_requested = False
        self.worker = subprocess.Popen(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            bufsize=1,
            env=env,
        )
        self.io_watch_id = GLib.io_add_watch(
            self.worker.stdout,
            GLib.IO_IN | GLib.IO_HUP | GLib.IO_ERR,
            self._on_worker_output,
        )

    def _on_worker_output(self, source, condition):
        if self.worker is None:
            return False
        if condition & GLib.IO_IN:
            line = source.readline()
            if line:
                self._handle_worker_line(line.strip())
                return True
        # EOF or HUP
        proc = self.worker
        action = self.action
        self.io_watch_id = None
        self.worker = None
        rc = proc.wait(timeout=1.0) if proc else -1
        err_out = ""
        if proc and proc.stderr:
            try:
                err_out = proc.stderr.read().strip()
            except Exception:
                pass
        if err_out:
            log(f"worker stderr: {err_out}")
        if action and not self.stop_requested:
            # Unexpected exit without DONE line
            log(f"worker exited unexpectedly rc={rc} during {action}")
            self._set_finger_state(present=False, needed=False)
            if action == "enroll":
                self.action = None
                self.EnrollStatus("enroll-unknown-error", True)
            elif action == "verify":
                self.action = None
                self.VerifyStatus("verify-unknown-error", True)
        return False

    def _handle_worker_line(self, line):
        if not line:
            return
        log(f"worker> {line}")
        parts = line.split()
        kind = parts[0]

        if kind == "EV" and len(parts) >= 2:
            ev = parts[1]
            a1 = int(parts[2]) if len(parts) > 2 else 0
            a2 = int(parts[3]) if len(parts) > 3 else 0

            if ev == "wait_finger":
                self._set_finger_state(present=False, needed=True)
            elif ev == "finger_down":
                self._set_finger_state(present=True, needed=True)
            elif ev == "capture_done":
                self._set_finger_state(present=False, needed=False)
            elif ev == "remove_finger":
                self._set_finger_state(present=True, needed=False)
            elif ev == "enroll_progress" and self.action == "enroll":
                pct = a1
                quality = a2
                if pct >= 100:
                    # Wait for DONE enroll to confirm template was saved
                    self.last_pct = 100
                elif pct > self.last_pct:
                    self.last_pct = pct
                    target_stage = min(ENROLL_STAGES - 1, max(1, (pct * ENROLL_STAGES) // 100))
                    if target_stage <= self.emitted_stages:
                        target_stage = min(ENROLL_STAGES - 1, self.emitted_stages + 1)
                    while self.emitted_stages < target_stage:
                        self.emitted_stages += 1
                        self.EnrollStatus("enroll-stage-passed", False)
                else:
                    # No progress on this scan -> ask user to retry
                    if quality != 0:
                        self.EnrollStatus("enroll-finger-not-centered", False)
                    else:
                        self.EnrollStatus("enroll-retry-scan", False)

        elif kind == "ERR":
            self._set_finger_state(present=False, needed=False)
            if self.action == "enroll":
                self.action = None
                self.EnrollStatus("enroll-disconnected", True)
            elif self.action == "verify":
                self.action = None
                self.VerifyStatus("verify-disconnected", True)

        elif kind == "DONE" and len(parts) >= 3:
            op = parts[1]
            ret = int(parts[2])
            self._set_finger_state(present=False, needed=False)

            if op == "enroll" and self.action == "enroll":
                tmpl_len = int(parts[3]) if len(parts) > 3 else 0
                finger = self.action_finger
                slot = self.action_slot
                self.action = None
                if self.stop_requested:
                    return
                if ret == 0 and tmpl_len > 0:
                    self.store.record_enrolled(self.claimed_user, finger, slot)
                    self.EnrollStatus("enroll-completed", True)
                else:
                    self.EnrollStatus("enroll-failed", True)

            elif op == "identify" and self.action == "verify":
                matched_slot = int(parts[3]) if len(parts) > 3 else 0
                target_finger = self.action_finger
                self.action = None
                if self.stop_requested:
                    return
                if ret == 0:
                    matched_name = None
                    if 1 <= matched_slot <= MAX_SLOTS:
                        matched_name = self.store.finger_for_slot(self.claimed_user, matched_slot)
                    if matched_name is None:
                        enrolled = self.store.list_fingers(self.claimed_user)
                        if len(enrolled) == 1:
                            matched_name = enrolled[0]
                    if target_finger == "any":
                        if matched_name:
                            self.VerifyFingerSelected(matched_name)
                        self.VerifyStatus("verify-match", True)
                    elif matched_name == target_finger or matched_name is None:
                        self.VerifyStatus("verify-match", True)
                    else:
                        self.VerifyStatus("verify-no-match", True)
                else:
                    self.VerifyStatus("verify-no-match", True)

    # --- net.reactivated.Fprint.Device Methods ---

    @dbus.service.method(DEV_IFACE, in_signature="s", out_signature="as", sender_keyword="sender")
    def ListEnrolledFingers(self, username, sender=None):
        user = self._resolve_username(username, sender)
        fingers = self.store.list_fingers(user)
        if not fingers:
            raise FprintError("NoEnrolledPrints", f"User '{user}' does not have any enrolled prints")
        return dbus.Array(fingers, signature="s")

    @dbus.service.method(DEV_IFACE, in_signature="s", out_signature="", sender_keyword="sender")
    def DeleteEnrolledFingers(self, username, sender=None):
        user = self._resolve_username(username, sender)
        self.store.delete_all(user)

    @dbus.service.method(DEV_IFACE, in_signature="", out_signature="", sender_keyword="sender")
    def DeleteEnrolledFingers2(self, sender=None):
        self._require_claim(sender)
        self.store.delete_all(self.claimed_user)

    @dbus.service.method(DEV_IFACE, in_signature="s", out_signature="", sender_keyword="sender")
    def DeleteEnrolledFinger(self, finger_name, sender=None):
        self._require_claim(sender)
        finger = str(finger_name)
        if finger not in VALID_FINGERS:
            raise FprintError("InvalidFingername", f"Invalid finger name: {finger}")
        if not self.store.delete_finger(self.claimed_user, finger):
            raise FprintError("NoEnrolledPrints", f"Finger '{finger}' is not enrolled")

    @dbus.service.method(DEV_IFACE, in_signature="s", out_signature="", sender_keyword="sender")
    def Claim(self, username, sender=None):
        if self.claimed_by and self.claimed_by != sender:
            raise FprintError("AlreadyInUse", "Device is already claimed")
        self.claimed_by = sender
        self.claimed_user = self._resolve_username(username, sender)
        log(f"claimed by {sender} for user '{self.claimed_user}'")
        self._emit_prop_changed({"num-enroll-stages": dbus.Int32(ENROLL_STAGES)})

    @dbus.service.method(DEV_IFACE, in_signature="", out_signature="", sender_keyword="sender")
    def Release(self, sender=None):
        self._require_claim(sender)
        self._stop_worker(wait=True)
        log(f"released by {sender}")
        self.claimed_by = None
        self.claimed_user = None
        self._emit_prop_changed({"num-enroll-stages": dbus.Int32(-1)})

    @dbus.service.method(DEV_IFACE, in_signature="s", out_signature="", sender_keyword="sender")
    def EnrollStart(self, finger_name, sender=None):
        self._require_claim(sender)
        if self.action is not None:
            raise FprintError("AlreadyInUse", f"Action '{self.action}' already in progress")
        finger = str(finger_name)
        if finger not in VALID_FINGERS:
            raise FprintError("InvalidFingername", f"Invalid finger name: {finger}")
        slot = self.store.allocate_slot(self.claimed_user, finger)
        if slot is None:
            # Device full (max 4 fingers on VFS7xxx BAuth)
            GLib.idle_add(lambda: (self.EnrollStatus("enroll-data-full", True), False)[1])
            return
        self.action = "enroll"
        self.action_finger = finger
        self.action_slot = slot
        self.last_pct = 0
        self.emitted_stages = 0
        self._spawn_worker(["enroll", str(slot)])

    @dbus.service.method(DEV_IFACE, in_signature="", out_signature="", sender_keyword="sender")
    def EnrollStop(self, sender=None):
        self._require_claim(sender)
        if self.action == "enroll" or self.worker is not None:
            self._stop_worker(wait=True)

    @dbus.service.method(DEV_IFACE, in_signature="s", out_signature="", sender_keyword="sender")
    def VerifyStart(self, finger_name, sender=None):
        self._require_claim(sender)
        if self.action is not None:
            raise FprintError("AlreadyInUse", f"Action '{self.action}' already in progress")
        finger = str(finger_name) if finger_name else "any"
        if finger != "any" and finger not in VALID_FINGERS:
            raise FprintError("InvalidFingername", f"Invalid finger name: {finger}")
        enrolled = self.store.list_fingers(self.claimed_user)
        if not enrolled or (finger != "any" and finger not in enrolled):
            raise FprintError("NoEnrolledPrints", "No enrolled fingerprints for verification")
        self.action = "verify"
        self.action_finger = finger
        self.VerifyFingerSelected(finger)
        self._spawn_worker(["identify"])

    @dbus.service.method(DEV_IFACE, in_signature="", out_signature="", sender_keyword="sender")
    def VerifyStop(self, sender=None):
        self._require_claim(sender)
        if self.action == "verify" or self.worker is not None:
            self._stop_worker(wait=True)

    # --- net.reactivated.Fprint.Device Signals ---

    @dbus.service.signal(DEV_IFACE, signature="s")
    def VerifyFingerSelected(self, finger_name):
        pass

    @dbus.service.signal(DEV_IFACE, signature="sb")
    def VerifyStatus(self, result, done):
        pass

    @dbus.service.signal(DEV_IFACE, signature="sb")
    def EnrollStatus(self, result, done):
        pass

    # --- org.freedesktop.DBus.Properties ---

    def _props_dict(self):
        return dbus.Dictionary(
            {
                "name": dbus.String("Samsung Validity VFS7xxx (G9209 TrustZone)"),
                "num-enroll-stages": dbus.Int32(ENROLL_STAGES if self.claimed_by else -1),
                "scan-type": dbus.String("press"),
                "finger-present": dbus.Boolean(self.finger_present),
                "finger-needed": dbus.Boolean(self.finger_needed),
            },
            signature="sv",
        )

    @dbus.service.method(PROPS_IFACE, in_signature="ss", out_signature="v")
    def Get(self, interface_name, property_name):
        if interface_name != DEV_IFACE:
            raise dbus.DBusException("org.freedesktop.DBus.Error.InvalidArgs", "Unknown interface")
        props = self._props_dict()
        if property_name not in props:
            raise dbus.DBusException("org.freedesktop.DBus.Error.InvalidArgs", f"Unknown property: {property_name}")
        return props[property_name]

    @dbus.service.method(PROPS_IFACE, in_signature="s", out_signature="a{sv}")
    def GetAll(self, interface_name):
        if interface_name != DEV_IFACE:
            raise dbus.DBusException("org.freedesktop.DBus.Error.InvalidArgs", "Unknown interface")
        return self._props_dict()

    @dbus.service.signal(PROPS_IFACE, signature="sa{sv}as")
    def PropertiesChanged(self, interface_name, changed_properties, invalidated_properties):
        pass


class FprintManager(dbus.service.Object):
    def __init__(self, bus):
        super().__init__(bus, MGR_PATH)

    @dbus.service.method(MGR_IFACE, in_signature="", out_signature="ao")
    def GetDevices(self):
        return dbus.Array([dbus.ObjectPath(DEV_PATH)], signature="o")

    @dbus.service.method(MGR_IFACE, in_signature="", out_signature="o")
    def GetDefaultDevice(self):
        return dbus.ObjectPath(DEV_PATH)


def main():
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    bus = dbus.SystemBus()
    bus_name = dbus.service.BusName(BUS_NAME, bus)
    store = PrintStore(STORE_DIR)
    mgr = FprintManager(bus)
    dev = FprintDevice(bus, store)

    loop = GLib.MainLoop()

    def on_term(*_args):
        log("shutting down")
        dev._stop_worker(wait=True)
        loop.quit()

    signal.signal(signal.SIGTERM, on_term)
    signal.signal(signal.SIGINT, on_term)

    log("started on net.reactivated.Fprint (Device/0 = Samsung VFS7xxx TrustZone)")
    loop.run()
    # keep references alive
    del bus_name, mgr, dev


if __name__ == "__main__":
    main()
