#!/usr/bin/env python3
"""
ModemManager1 (MM 1.24) D-Bus Bridge for SM-G9209 VoLTE & SMS-over-IMS Daemon.

Exposes org.freedesktop.ModemManager1 on the system D-Bus so native GNOME /
Debian apps (gnome-calls, chatty, mmcli) seamlessly handle 4G VoLTE voice calls
and SMS-over-IMS while keeping QMAP multi-PDN 4G data running.
"""

import logging
import subprocess
import threading
import time
import uuid

import gi
gi.require_version("Gio", "2.0")
gi.require_version("GLib", "2.0")
from gi.repository import Gio, GLib

LOG = logging.getLogger("g9209-mm1")

ROOT_PATH = "/org/freedesktop/ModemManager1"
MODEM_PATH = "/org/freedesktop/ModemManager1/Modem/0"
SIM_PATH = "/org/freedesktop/ModemManager1/SIM/0"

# MM1 enums verified against Debian 13 libmm-glib.so.0
MM_MODEM_LOCK_NONE = 1
MM_MODEM_STATE_REGISTERED = 8
MM_MODEM_STATE_CONNECTED = 11
MM_MODEM_POWER_STATE_ON = 3
MM_MODEM_ACCESS_TECH_LTE = 16384  # 1 << 14

MM_CALL_STATE_UNKNOWN = 0
MM_CALL_STATE_DIALING = 1
MM_CALL_STATE_RINGING_OUT = 2
MM_CALL_STATE_RINGING_IN = 3
MM_CALL_STATE_ACTIVE = 4
MM_CALL_STATE_TERMINATED = 7

MM_CALL_DIR_INCOMING = 1
MM_CALL_DIR_OUTGOING = 2

MM_CALL_REASON_UNKNOWN = 0
MM_CALL_REASON_OUTGOING_STARTED = 1
MM_CALL_REASON_INCOMING_NEW = 2
MM_CALL_REASON_ACCEPTED = 3
MM_CALL_REASON_TERMINATED = 4
MM_CALL_REASON_REFUSED_OR_BUSY = 5
MM_CALL_REASON_ERROR = 6

MM_SMS_STATE_UNKNOWN = 0
MM_SMS_STATE_STORED = 1
MM_SMS_STATE_RECEIVED = 3
MM_SMS_STATE_SENDING = 4
MM_SMS_STATE_SENT = 5

MM_SMS_PDU_DELIVER = 1
MM_SMS_PDU_SUBMIT = 2
MM_SMS_STORAGE_ME = 2


ROOT_XML = """<node>
  <interface name="org.freedesktop.DBus.ObjectManager">
    <method name="GetManagedObjects">
      <arg type="a{oa{sa{sv}}}" name="objects" direction="out"/>
    </method>
    <signal name="InterfacesAdded">
      <arg type="o" name="object_path"/>
      <arg type="a{sa{sv}}" name="interfaces_and_properties"/>
    </signal>
    <signal name="InterfacesRemoved">
      <arg type="o" name="object_path"/>
      <arg type="as" name="interfaces"/>
    </signal>
  </interface>
  <interface name="org.freedesktop.ModemManager1">
    <method name="ScanDevices"/>
    <method name="SetLogging"><arg type="s" name="level" direction="in"/></method>
    <method name="ReportKernelEvent"><arg type="a{sv}" name="properties" direction="in"/></method>
    <method name="InhibitDevice"><arg type="s" name="uid" direction="in"/><arg type="b" name="inhibit" direction="in"/></method>
    <property type="s" name="Version" access="read"/>
  </interface>
</node>"""

SIM_XML = """<node>
  <interface name="org.freedesktop.ModemManager1.Sim">
    <method name="SendPin"><arg type="s" name="pin" direction="in"/></method>
    <method name="SendPuk"><arg type="s" name="puk" direction="in"/><arg type="s" name="pin" direction="in"/></method>
    <method name="EnablePin"><arg type="s" name="pin" direction="in"/><arg type="b" name="enabled" direction="in"/></method>
    <method name="ChangePin"><arg type="s" name="old_pin" direction="in"/><arg type="s" name="new_pin" direction="in"/></method>
    <method name="SetPreferredNetworks"><arg type="a(su)" name="preferred_networks" direction="in"/></method>
    <property type="b" name="Active" access="read"/>
    <property type="s" name="SimIdentifier" access="read"/>
    <property type="s" name="Imsi" access="read"/>
    <property type="s" name="Eid" access="read"/>
    <property type="s" name="OperatorIdentifier" access="read"/>
    <property type="s" name="OperatorName" access="read"/>
    <property type="as" name="EmergencyNumbers" access="read"/>
    <property type="a(su)" name="PreferredNetworks" access="read"/>
    <property type="ay" name="Gid1" access="read"/>
    <property type="ay" name="Gid2" access="read"/>
    <property type="u" name="SimType" access="read"/>
    <property type="u" name="EsimStatus" access="read"/>
    <property type="u" name="Removability" access="read"/>
  </interface>
</node>"""

MODEM_XML = """<node>
  <interface name="org.freedesktop.ModemManager1.Modem">
    <method name="Enable"><arg type="b" name="enable" direction="in"/></method>
    <method name="ListBearers"><arg type="ao" name="bearers" direction="out"/></method>
    <method name="CreateBearer"><arg type="a{sv}" name="properties" direction="in"/><arg type="o" name="path" direction="out"/></method>
    <method name="DeleteBearer"><arg type="o" name="bearer" direction="in"/></method>
    <method name="Reset"/>
    <method name="FactoryReset"><arg type="s" name="code" direction="in"/></method>
    <method name="SetPowerState"><arg type="u" name="state" direction="in"/></method>
    <method name="SetCurrentCapabilities"><arg type="u" name="capabilities" direction="in"/></method>
    <method name="SetCurrentModes"><arg type="(uu)" name="modes" direction="in"/></method>
    <method name="SetCurrentBands"><arg type="au" name="bands" direction="in"/></method>
    <method name="SetPrimarySimSlot"><arg type="u" name="sim_slot" direction="in"/></method>
    <method name="GetCellInfo"><arg type="aa{sv}" name="cell_info" direction="out"/></method>
    <method name="Command"><arg type="s" name="cmd" direction="in"/><arg type="u" name="timeout" direction="in"/><arg type="s" name="response" direction="out"/></method>
    <signal name="StateChanged"><arg type="i" name="old"/><arg type="i" name="new"/><arg type="u" name="reason"/></signal>
    <property type="o" name="Sim" access="read"/>
    <property type="ao" name="SimSlots" access="read"/>
    <property type="u" name="PrimarySimSlot" access="read"/>
    <property type="ao" name="Bearers" access="read"/>
    <property type="au" name="SupportedCapabilities" access="read"/>
    <property type="u" name="CurrentCapabilities" access="read"/>
    <property type="u" name="MaxBearers" access="read"/>
    <property type="u" name="MaxActiveBearers" access="read"/>
    <property type="u" name="MaxActiveMultiplexedBearers" access="read"/>
    <property type="s" name="Manufacturer" access="read"/>
    <property type="s" name="Model" access="read"/>
    <property type="s" name="Revision" access="read"/>
    <property type="s" name="CarrierConfiguration" access="read"/>
    <property type="s" name="CarrierConfigurationRevision" access="read"/>
    <property type="s" name="HardwareRevision" access="read"/>
    <property type="s" name="DeviceIdentifier" access="read"/>
    <property type="s" name="Device" access="read"/>
    <property type="s" name="Physdev" access="read"/>
    <property type="as" name="Drivers" access="read"/>
    <property type="s" name="Plugin" access="read"/>
    <property type="s" name="PrimaryPort" access="read"/>
    <property type="a(su)" name="Ports" access="read"/>
    <property type="s" name="EquipmentIdentifier" access="read"/>
    <property type="u" name="UnlockRequired" access="read"/>
    <property type="a{uu}" name="UnlockRetries" access="read"/>
    <property type="i" name="State" access="read"/>
    <property type="u" name="StateFailedReason" access="read"/>
    <property type="u" name="AccessTechnologies" access="read"/>
    <property type="(ub)" name="SignalQuality" access="read"/>
    <property type="as" name="OwnNumbers" access="read"/>
    <property type="u" name="PowerState" access="read"/>
    <property type="a(uu)" name="SupportedModes" access="read"/>
    <property type="(uu)" name="CurrentModes" access="read"/>
    <property type="au" name="SupportedBands" access="read"/>
    <property type="au" name="CurrentBands" access="read"/>
    <property type="u" name="SupportedIpFamilies" access="read"/>
  </interface>
  <interface name="org.freedesktop.ModemManager1.Modem.Simple">
    <method name="Connect"><arg type="a{sv}" name="properties" direction="in"/><arg type="o" name="bearer" direction="out"/></method>
    <method name="Disconnect"><arg type="o" name="bearer" direction="in"/></method>
    <method name="GetStatus"><arg type="a{sv}" name="properties" direction="out"/></method>
  </interface>
  <interface name="org.freedesktop.ModemManager1.Modem.Modem3gpp">
    <method name="Register"><arg type="s" name="operator_id" direction="in"/></method>
    <method name="Scan"><arg type="aa{sv}" name="results" direction="out"/></method>
    <method name="SetEpsUeModeOperation"><arg type="u" name="mode" direction="in"/></method>
    <method name="SetInitialEpsBearerSettings"><arg type="a{sv}" name="settings" direction="in"/></method>
    <method name="SetNr5gRegistrationSettings"><arg type="a{sv}" name="properties" direction="in"/></method>
    <method name="DisableFacilityLock"><arg type="(us)" name="properties" direction="in"/></method>
    <method name="SetCarrierLock"><arg type="ay" name="data" direction="in"/></method>
    <method name="SetPacketServiceState"><arg type="u" name="state" direction="in"/></method>
    <property type="s" name="Imei" access="read"/>
    <property type="u" name="RegistrationState" access="read"/>
    <property type="a{sv}" name="NetworkRejection" access="read"/>
    <property type="s" name="OperatorCode" access="read"/>
    <property type="s" name="OperatorName" access="read"/>
    <property type="u" name="EnabledFacilityLocks" access="read"/>
    <property type="u" name="SubscriptionState" access="read"/>
    <property type="u" name="EpsUeModeOperation" access="read"/>
    <property type="a(ubay)" name="Pco" access="read"/>
    <property type="o" name="InitialEpsBearer" access="read"/>
    <property type="a{sv}" name="InitialEpsBearerSettings" access="read"/>
    <property type="u" name="PacketServiceState" access="read"/>
    <property type="a{sv}" name="Nr5gRegistrationSettings" access="read"/>
  </interface>
  <interface name="org.freedesktop.ModemManager1.Modem.Voice">
    <method name="ListCalls"><arg type="ao" name="result" direction="out"/></method>
    <method name="DeleteCall"><arg type="o" name="path" direction="in"/></method>
    <method name="CreateCall"><arg type="a{sv}" name="properties" direction="in"/><arg type="o" name="path" direction="out"/></method>
    <method name="HoldAndAccept"/>
    <method name="HangupAndAccept"/>
    <method name="HangupAll"/>
    <method name="Transfer"/>
    <method name="CallWaitingSetup"><arg type="b" name="enable" direction="in"/></method>
    <method name="CallWaitingQuery"><arg type="b" name="status" direction="out"/></method>
    <signal name="CallAdded"><arg type="o" name="path"/></signal>
    <signal name="CallDeleted"><arg type="o" name="path"/></signal>
    <property type="ao" name="Calls" access="read"/>
    <property type="b" name="EmergencyOnly" access="read"/>
  </interface>
  <interface name="org.freedesktop.ModemManager1.Modem.Messaging">
    <method name="List"><arg type="ao" name="result" direction="out"/></method>
    <method name="SetDefaultStorage"><arg type="u" name="storage" direction="in"/></method>
    <method name="Delete"><arg type="o" name="path" direction="in"/></method>
    <method name="Create"><arg type="a{sv}" name="properties" direction="in"/><arg type="o" name="path" direction="out"/></method>
    <signal name="Added"><arg type="o" name="path"/><arg type="b" name="received"/></signal>
    <signal name="Deleted"><arg type="o" name="path"/></signal>
    <property type="ao" name="Messages" access="read"/>
    <property type="au" name="SupportedStorages" access="read"/>
    <property type="u" name="DefaultStorage" access="read"/>
  </interface>
</node>"""

CALL_XML = """<node>
  <interface name="org.freedesktop.ModemManager1.Call">
    <method name="Start"/>
    <method name="Accept"/>
    <method name="Deflect"><arg type="s" name="number" direction="in"/></method>
    <method name="JoinMultiparty"/>
    <method name="LeaveMultiparty"/>
    <method name="Hangup"/>
    <method name="SendDtmf"><arg type="s" name="dtmf" direction="in"/></method>
    <signal name="DtmfReceived"><arg type="s" name="dtmf"/></signal>
    <signal name="StateChanged"><arg type="i" name="old"/><arg type="i" name="new"/><arg type="u" name="reason"/></signal>
    <property type="i" name="State" access="read"/>
    <property type="i" name="StateReason" access="read"/>
    <property type="i" name="Direction" access="read"/>
    <property type="s" name="Number" access="read"/>
    <property type="b" name="Multiparty" access="read"/>
    <property type="s" name="AudioPort" access="read"/>
    <property type="a{sv}" name="AudioFormat" access="read"/>
  </interface>
</node>"""

SMS_XML = """<node>
  <interface name="org.freedesktop.ModemManager1.Sms">
    <method name="Send"/>
    <method name="Store"><arg type="u" name="storage" direction="in"/></method>
    <property type="u" name="State" access="read"/>
    <property type="u" name="PduType" access="read"/>
    <property type="s" name="Number" access="read"/>
    <property type="s" name="Text" access="read"/>
    <property type="ay" name="Data" access="read"/>
    <property type="s" name="SMSC" access="read"/>
    <property type="(uv)" name="Validity" access="read"/>
    <property type="i" name="Class" access="read"/>
    <property type="u" name="TeleserviceId" access="read"/>
    <property type="u" name="ServiceCategory" access="read"/>
    <property type="b" name="DeliveryReportRequest" access="read"/>
    <property type="u" name="MessageReference" access="read"/>
    <property type="s" name="Timestamp" access="read"/>
    <property type="s" name="DischargeTimestamp" access="read"/>
    <property type="u" name="DeliveryState" access="read"/>
    <property type="u" name="Storage" access="read"/>
  </interface>
</node>"""


def _iso_now():
    return time.strftime("%Y-%m-%dT%H:%M:%S+08:00")



# ── 硬件标识：运行时读取，绝不硬编码 ─────────────────────────────
# IMEI 属于设备唯一标识，不能写进源码（否则会随仓库公开）。
# 运行时从 modem 读；读不到就返回空串，ModemManager 侧允许为空。
_IMEI_CACHE = None


def _read_imei():
    """从 QMI DMS 服务读 IMEI，带缓存。失败返回空串。"""
    global _IMEI_CACHE
    if _IMEI_CACHE is not None:
        return _IMEI_CACHE
    imei = ""
    try:
        out = subprocess.run(
            ["qmicli", "-d", "/dev/wwan0qmi0", "--dms-get-ids"],
            capture_output=True, text=True, timeout=10,
        ).stdout
        for line in out.splitlines():
            if "IMEI:" in line and "IMEI SV" not in line:
                imei = line.split(":", 1)[1].strip().strip("'")
                break
    except Exception:
        imei = ""
    _IMEI_CACHE = imei
    return imei

class MM1Bridge:
    def __init__(self, daemon):
        self.d = daemon
        self.bus = None
        self.loop = None
        self.thread = None
        self.owner_id = 0
        self.reg_ids = []
        self.lock = threading.Lock()

        self.root_node = Gio.DBusNodeInfo.new_for_xml(ROOT_XML)
        self.sim_node = Gio.DBusNodeInfo.new_for_xml(SIM_XML)
        self.modem_node = Gio.DBusNodeInfo.new_for_xml(MODEM_XML)
        self.call_node = Gio.DBusNodeInfo.new_for_xml(CALL_XML)
        self.sms_node = Gio.DBusNodeInfo.new_for_xml(SMS_XML)

        self.calls = {}      # path -> dict
        self.call_seq = 0
        self.call_reg = {}   # path -> [reg_id]

        self.messages = {}   # path -> dict
        self.sms_seq = 0
        self.sms_reg = {}    # path -> [reg_id]

    def start(self):
        self.loop = GLib.MainLoop()
        self.thread = threading.Thread(target=self._run_loop, daemon=True)
        self.thread.start()

    def stop(self):
        if self.owner_id:
            try:
                Gio.bus_unown_name(self.owner_id)
            except Exception:
                pass
        if self.loop and self.loop.is_running():
            self.loop.quit()

    def _switch_pw_voice_profile(self, speaker_on):
        """Switch PipeWire zeroflte card between Voice Call (Mic, Speaker) and Voice Call (Earpiece, Mic)."""
        try:
            env = {**__import__("os").environ, "XDG_RUNTIME_DIR": "/run/user/0"}
            raw = subprocess.check_output(["pw-dump"], env=env, text=True, timeout=3)
            import json as _json
            for obj in _json.loads(raw):
                props = obj.get("info", {}).get("props", {})
                if props.get("alsa.card_name") != "zeroflte":
                    continue
                card_id = obj["id"]
                target_sub = "Speaker" if speaker_on else "Earpiece"
                for p in obj.get("info", {}).get("params", {}).get("EnumProfile", []):
                    pname = p.get("name", "")
                    if "Voice Call" in pname and target_sub in pname:
                        subprocess.run(["wpctl", "set-profile", str(card_id), str(p["index"])], env=env, check=False)
                        LOG.info("CallAudio -> PipeWire card %d profile %d (%s)", card_id, p["index"], pname)
                        return
        except Exception as e:
            LOG.warning("CallAudio PipeWire profile switch failed: %s", e)

    def _subscribe_callaudio(self):
        try:
            sbus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
            self._ca_mode = 0
            def _on_ca_prop(conn, sender, path, iface, sig, params):
                if_name, changed, _ = params.unpack()
                if if_name != "org.mobian_project.CallAudio":
                    return
                if "AudioMode" in changed:
                    self._ca_mode = int(changed["AudioMode"])
                if "SpeakerState" in changed and self._ca_mode == 1:
                    sp_on = bool(changed["SpeakerState"])
                    threading.Thread(target=self._switch_pw_voice_profile, args=(sp_on,), daemon=True).start()
            sbus.signal_subscribe(
                "org.mobian_project.CallAudio",
                "org.freedesktop.DBus.Properties",
                "PropertiesChanged",
                "/org/mobian_project/CallAudio",
                None,
                Gio.DBusSignalFlags.NONE,
                _on_ca_prop,
            )
            self._sbus = sbus
            LOG.info("Subscribed to CallAudio SpeakerState -> PipeWire Voice Call profile switcher")
        except Exception as e:
            LOG.warning("CallAudio subscription failed: %s", e)

    def _run_loop(self):
        self.bus = Gio.bus_get_sync(Gio.BusType.SYSTEM, None)
        self._register_static_objects()
        self.owner_id = Gio.bus_own_name_on_connection(
            self.bus,
            "org.freedesktop.ModemManager1",
            Gio.BusNameOwnerFlags.ALLOW_REPLACEMENT | Gio.BusNameOwnerFlags.REPLACE,
            lambda conn, name: LOG.info("Acquired D-Bus name %s", name),
            lambda conn, name: LOG.warning("Lost D-Bus name %s", name),
        )
        self._subscribe_callaudio()
        self.loop.run()

    def _emit(self, path, iface, sig, variant):
        if not self.bus:
            return
        try:
            self.bus.emit_signal(None, path, iface, sig, variant)
        except Exception as e:
            LOG.debug("D-Bus emit %s.%s failed: %s", iface, sig, e)

    def _emit_props(self, path, iface, changed_dict):
        v = GLib.Variant("(sa{sv}as)", (iface, changed_dict, []))
        self._emit(path, "org.freedesktop.DBus.Properties", "PropertiesChanged", v)

    # ------------------------------------------------------------------
    # Property Dictionaries
    # ------------------------------------------------------------------
    def _sim_props(self):
        return {
            "Active": GLib.Variant("b", True),
            "SimIdentifier": GLib.Variant("s", getattr(self.d, "iccid", "") or ""),
            "Imsi": GLib.Variant("s", self.d.imsi or ""),
            "Eid": GLib.Variant("s", ""),
            "OperatorIdentifier": GLib.Variant("s", "46011"),
            "OperatorName": GLib.Variant("s", "中国电信"),
            "EmergencyNumbers": GLib.Variant("as", ["110", "119", "120", "122", "112"]),
            "PreferredNetworks": GLib.Variant("a(su)", []),
            "Gid1": GLib.Variant("ay", b""),
            "Gid2": GLib.Variant("ay", b""),
            "SimType": GLib.Variant("u", 0),
            "EsimStatus": GLib.Variant("u", 0),
            "Removability": GLib.Variant("u", 0),
        }

    def _own_numbers(self):
        uri = getattr(self.d, "my_uri", "") or ""
        if "sip:" in uri:
            num = uri.split("sip:", 1)[1].split("@", 1)[0]
            if num:
                return [num]
        return []

    def _modem_props(self):
        state = MM_MODEM_STATE_CONNECTED if self.d.ctnet_ip4 else MM_MODEM_STATE_REGISTERED
        sig = getattr(self.d, "signal_pct", 92)
        return {
            "Sim": GLib.Variant("o", SIM_PATH),
            "SimSlots": GLib.Variant("ao", []),
            "PrimarySimSlot": GLib.Variant("u", 0),
            "Bearers": GLib.Variant("ao", []),
            "SupportedCapabilities": GLib.Variant("au", [12, 10, 8, 14]),
            "CurrentCapabilities": GLib.Variant("u", 14),
            "MaxBearers": GLib.Variant("u", 2),
            "MaxActiveBearers": GLib.Variant("u", 2),
            "MaxActiveMultiplexedBearers": GLib.Variant("u", 254),
            "Manufacturer": GLib.Variant("s", "QUALCOMM INCORPORATED"),
            "Model": GLib.Variant("s", "SM-G9209 VoLTE"),
            "Revision": GLib.Variant("s", "MPSS.BO.2.0.1.c3.5"),
            "CarrierConfiguration": GLib.Variant("s", "CTCC VoLTE"),
            "CarrierConfigurationRevision": GLib.Variant("s", "1"),
            "HardwareRevision": GLib.Variant("s", "20000"),
            "DeviceIdentifier": GLib.Variant("s", "fe6eb4c43171766e1e084ec12729b1a19942bac5"),
            "Device": GLib.Variant("s", "/sys/devices/platform/155c0000.pcie/pci0001:00/0001:00:00.0/0001:01:00.0"),
            "Physdev": GLib.Variant("s", "/sys/devices/platform/155c0000.pcie/pci0001:00/0001:00:00.0/0001:01:00.0"),
            "Drivers": GLib.Variant("as", ["mhi-pci-generic", "rmnet"]),
            "Plugin": GLib.Variant("s", "generic"),
            "PrimaryPort": GLib.Variant("s", "wwan0qmi0"),
            "Ports": GLib.Variant("a(su)", [("mhi_hwip0", 2), ("wwan0qmi0", 6)]),
            "EquipmentIdentifier": GLib.Variant("s", _read_imei()),
            "UnlockRequired": GLib.Variant("u", MM_MODEM_LOCK_NONE),
            "UnlockRetries": GLib.Variant("a{uu}", {}),
            "State": GLib.Variant("i", state),
            "StateFailedReason": GLib.Variant("u", 0),
            "AccessTechnologies": GLib.Variant("u", MM_MODEM_ACCESS_TECH_LTE),
            "SignalQuality": GLib.Variant("(ub)", (sig, True)),
            "OwnNumbers": GLib.Variant("as", self._own_numbers()),
            "PowerState": GLib.Variant("u", MM_MODEM_POWER_STATE_ON),
            "SupportedModes": GLib.Variant("a(uu)", [(14, 8), (12, 8)]),
            "CurrentModes": GLib.Variant("(uu)", (14, 8)),
            "SupportedBands": GLib.Variant("au", [1, 3, 5, 38, 39, 40, 41]),
            "CurrentBands": GLib.Variant("au", [1, 3, 5, 38, 39, 40, 41]),
            "SupportedIpFamilies": GLib.Variant("u", 7),
        }

    def _3gpp_props(self):
        return {
            "Imei": GLib.Variant("s", _read_imei()),
            "RegistrationState": GLib.Variant("u", 1),
            "NetworkRejection": GLib.Variant("a{sv}", {}),
            "OperatorCode": GLib.Variant("s", "46011"),
            "OperatorName": GLib.Variant("s", "中国电信"),
            "EnabledFacilityLocks": GLib.Variant("u", 0),
            "SubscriptionState": GLib.Variant("u", 0),
            "EpsUeModeOperation": GLib.Variant("u", 3),
            "Pco": GLib.Variant("a(ubay)", []),
            "InitialEpsBearer": GLib.Variant("o", "/"),
            "InitialEpsBearerSettings": GLib.Variant("a{sv}", {"apn": GLib.Variant("s", "ctnet")}),
            "PacketServiceState": GLib.Variant("u", 2),
            "Nr5gRegistrationSettings": GLib.Variant("a{sv}", {}),
        }

    def _voice_props(self):
        with self.lock:
            paths = list(self.calls.keys())
        return {
            "Calls": GLib.Variant("ao", paths),
            "EmergencyOnly": GLib.Variant("b", False),
        }

    def _msg_props(self):
        with self.lock:
            paths = list(self.messages.keys())
        return {
            "Messages": GLib.Variant("ao", paths),
            "SupportedStorages": GLib.Variant("au", [MM_SMS_STORAGE_ME]),
            "DefaultStorage": GLib.Variant("u", MM_SMS_STORAGE_ME),
        }

    def _call_props(self, c):
        return {
            "State": GLib.Variant("i", c["state"]),
            "StateReason": GLib.Variant("i", c["reason"]),
            "Direction": GLib.Variant("i", c["direction"]),
            "Number": GLib.Variant("s", c["number"]),
            "Multiparty": GLib.Variant("b", False),
            "AudioPort": GLib.Variant("s", ""),
            "AudioFormat": GLib.Variant("a{sv}", {}),
        }

    def _sms_props(self, m):
        return {
            "State": GLib.Variant("u", m["state"]),
            "PduType": GLib.Variant("u", m["pdu_type"]),
            "Number": GLib.Variant("s", m["number"]),
            "Text": GLib.Variant("s", m["text"]),
            "Data": GLib.Variant("ay", b""),
            "SMSC": GLib.Variant("s", self.d.smsc or ""),
            "Validity": GLib.Variant("(uv)", (0, GLib.Variant("b", False))),
            "Class": GLib.Variant("i", -1),
            "TeleserviceId": GLib.Variant("u", 0),
            "ServiceCategory": GLib.Variant("u", 0),
            "DeliveryReportRequest": GLib.Variant("b", False),
            "MessageReference": GLib.Variant("u", m.get("mr", 0)),
            "Timestamp": GLib.Variant("s", m.get("ts", "")),
            "DischargeTimestamp": GLib.Variant("s", ""),
            "DeliveryState": GLib.Variant("u", 256),
            "Storage": GLib.Variant("u", MM_SMS_STORAGE_ME),
        }

    # ------------------------------------------------------------------
    # Static Object Registration
    # ------------------------------------------------------------------
    def _register_static_objects(self):
        for iface in self.root_node.interfaces:
            self.bus.register_object(
                ROOT_PATH, iface,
                self._on_root_method, self._on_root_get_prop, None,
            )
        for iface in self.sim_node.interfaces:
            self.bus.register_object(
                SIM_PATH, iface,
                self._on_sim_method, self._on_sim_get_prop, None,
            )
        for iface in self.modem_node.interfaces:
            self.bus.register_object(
                MODEM_PATH, iface,
                self._on_modem_method, self._on_modem_get_prop, None,
            )

    # ------------------------------------------------------------------
    # Root / ObjectManager Handlers
    # ------------------------------------------------------------------
    def _on_root_get_prop(self, conn, sender, path, iface, prop):
        if prop == "Version":
            return GLib.Variant("s", "1.24.0")
        return None

    def _on_root_method(self, conn, sender, path, iface, method, params, inv):
        if iface == "org.freedesktop.DBus.ObjectManager" and method == "GetManagedObjects":
            objs = {
                MODEM_PATH: {
                    "org.freedesktop.ModemManager1.Modem": self._modem_props(),
                    "org.freedesktop.ModemManager1.Modem.Simple": {},
                    "org.freedesktop.ModemManager1.Modem.Modem3gpp": self._3gpp_props(),
                    "org.freedesktop.ModemManager1.Modem.Voice": self._voice_props(),
                    "org.freedesktop.ModemManager1.Modem.Messaging": self._msg_props(),
                },
            }
            inv.return_value(GLib.Variant("(a{oa{sa{sv}}})", (objs,)))
        else:
            inv.return_value(None)

    # ------------------------------------------------------------------
    # SIM Handlers
    # ------------------------------------------------------------------
    def _on_sim_get_prop(self, conn, sender, path, iface, prop):
        return self._sim_props().get(prop)

    def _on_sim_method(self, conn, sender, path, iface, method, params, inv):
        inv.return_value(None)

    # ------------------------------------------------------------------
    # Modem Handlers
    # ------------------------------------------------------------------
    def _on_modem_get_prop(self, conn, sender, path, iface, prop):
        if iface == "org.freedesktop.ModemManager1.Modem":
            return self._modem_props().get(prop)
        if iface == "org.freedesktop.ModemManager1.Modem.Modem3gpp":
            return self._3gpp_props().get(prop)
        if iface == "org.freedesktop.ModemManager1.Modem.Voice":
            return self._voice_props().get(prop)
        if iface == "org.freedesktop.ModemManager1.Modem.Messaging":
            return self._msg_props().get(prop)
        return None

    def _on_modem_method(self, conn, sender, path, iface, method, params, inv):
        if iface == "org.freedesktop.ModemManager1.Modem":
            if method == "ListBearers":
                inv.return_value(GLib.Variant("(ao)", ([],)))
            elif method == "CreateBearer":
                inv.return_value(GLib.Variant("(o)", ("/",)))
            elif method == "GetCellInfo":
                inv.return_value(GLib.Variant("(aa{sv})", ([],)))
            elif method == "Command":
                inv.return_value(GLib.Variant("(s)", ("",)))
            else:
                inv.return_value(None)
            return

        if iface == "org.freedesktop.ModemManager1.Modem.Simple":
            if method == "Connect":
                inv.return_value(GLib.Variant("(o)", ("/",)))
            elif method == "GetStatus":
                st = {
                    "state": GLib.Variant("u", MM_MODEM_STATE_CONNECTED if self.d.ctnet_ip4 else MM_MODEM_STATE_REGISTERED),
                    "signal-quality": GLib.Variant("(ub)", (92, True)),
                    "access-technologies": GLib.Variant("u", MM_MODEM_ACCESS_TECH_LTE),
                    "m3gpp-registration-state": GLib.Variant("u", 1),
                    "m3gpp-operator-code": GLib.Variant("s", "46011"),
                    "m3gpp-operator-name": GLib.Variant("s", "中国电信"),
                }
                inv.return_value(GLib.Variant("(a{sv})", (st,)))
            else:
                inv.return_value(None)
            return

        if iface == "org.freedesktop.ModemManager1.Modem.Modem3gpp":
            if method == "Scan":
                inv.return_value(GLib.Variant("(aa{sv})", ([],)))
            else:
                inv.return_value(None)
            return

        if iface == "org.freedesktop.ModemManager1.Modem.Voice":
            if method == "ListCalls":
                with self.lock:
                    inv.return_value(GLib.Variant("(ao)", (list(self.calls.keys()),)))
            elif method == "CreateCall":
                props = params.unpack()[0]
                number = str(props.get("number", ""))
                cpath = self._create_call_obj(number, MM_CALL_DIR_OUTGOING, MM_CALL_STATE_UNKNOWN, MM_CALL_REASON_UNKNOWN)
                inv.return_value(GLib.Variant("(o)", (cpath,)))
            elif method == "DeleteCall":
                cpath = params.unpack()[0]
                self._remove_call_obj(cpath)
                inv.return_value(None)
            elif method in ("HangupAll", "HangupAndAccept"):
                self.d.hangup_call(reject=False)
                inv.return_value(None)
            elif method == "CallWaitingQuery":
                inv.return_value(GLib.Variant("(b)", (False,)))
            else:
                inv.return_value(None)
            return

        if iface == "org.freedesktop.ModemManager1.Modem.Messaging":
            if method == "List":
                with self.lock:
                    inv.return_value(GLib.Variant("(ao)", (list(self.messages.keys()),)))
            elif method == "Create":
                props = params.unpack()[0]
                number = str(props.get("number", ""))
                text = str(props.get("text", ""))
                spath = self._create_sms_obj(number, text, MM_SMS_STATE_STORED, MM_SMS_PDU_SUBMIT, received=False)
                inv.return_value(GLib.Variant("(o)", (spath,)))
            elif method == "Delete":
                spath = params.unpack()[0]
                self._remove_sms_obj(spath)
                inv.return_value(None)
            else:
                inv.return_value(None)
            return

        inv.return_value(None)

    # ------------------------------------------------------------------
    # Call Object Lifecycle (Synced with VolteDaemon)
    # ------------------------------------------------------------------
    def _create_call_obj(self, number, direction, state, reason, sip_call_id=None):
        with self.lock:
            self.call_seq += 1
            cpath = f"/org/freedesktop/ModemManager1/Call/{self.call_seq}"
            c = {
                "path": cpath,
                "number": number,
                "direction": direction,
                "state": state,
                "reason": reason,
                "sip_call_id": sip_call_id,
            }
            self.calls[cpath] = c
            if self.bus:
                rids = []
                for iface in self.call_node.interfaces:
                    rids.append(self.bus.register_object(cpath, iface, self._on_call_method, self._on_call_get_prop, None))
                self.call_reg[cpath] = rids
        if self.bus:
            self._emit_props(MODEM_PATH, "org.freedesktop.ModemManager1.Modem.Voice", {"Calls": GLib.Variant("ao", list(self.calls.keys()))})
            self._emit(MODEM_PATH, "org.freedesktop.ModemManager1.Modem.Voice", "CallAdded", GLib.Variant("(o)", (cpath,)))
        return cpath

    def _remove_call_obj(self, cpath):
        with self.lock:
            if cpath not in self.calls:
                return
            self.calls.pop(cpath, None)
            rids = self.call_reg.pop(cpath, [])
            for rid in rids:
                try:
                    self.bus.unregister_object(rid)
                except Exception:
                    pass
            paths = list(self.calls.keys())
        if self.bus:
            self._emit_props(MODEM_PATH, "org.freedesktop.ModemManager1.Modem.Voice", {"Calls": GLib.Variant("ao", paths)})
            self._emit(MODEM_PATH, "org.freedesktop.ModemManager1.Modem.Voice", "CallDeleted", GLib.Variant("(o)", (cpath,)))

    def _set_call_state(self, cpath, new_state, reason):
        with self.lock:
            c = self.calls.get(cpath)
            if not c:
                return
            old_state = c["state"]
            if old_state == new_state:
                return
            c["state"] = new_state
            c["reason"] = reason
        if self.bus:
            self._emit(cpath, "org.freedesktop.ModemManager1.Call", "StateChanged",
                       GLib.Variant("(iiu)", (old_state, new_state, reason)))
            self._emit_props(cpath, "org.freedesktop.ModemManager1.Call", {
                "State": GLib.Variant("i", new_state),
                "StateReason": GLib.Variant("i", reason),
            })

    def _find_call_by_sip_id(self, sip_cid):
        with self.lock:
            for cpath, c in self.calls.items():
                if c.get("sip_call_id") == sip_cid:
                    return cpath
        return None

    def on_sip_incoming_call(self, sip_cid, number):
        self._create_call_obj(number, MM_CALL_DIR_INCOMING, MM_CALL_STATE_RINGING_IN, MM_CALL_REASON_INCOMING_NEW, sip_call_id=sip_cid)

    def on_sip_call_state(self, sip_cid, number, sip_state, reason=MM_CALL_REASON_UNKNOWN):
        cpath = self._find_call_by_sip_id(sip_cid)
        if not cpath:
            # CLI-initiated outgoing call -> also expose to gnome-calls
            if sip_state == "dialing":
                self._create_call_obj(number, MM_CALL_DIR_OUTGOING, MM_CALL_STATE_DIALING, MM_CALL_REASON_OUTGOING_STARTED, sip_call_id=sip_cid)
            return
        mapping = {
            "dialing": (MM_CALL_STATE_DIALING, MM_CALL_REASON_OUTGOING_STARTED),
            "ringing": (MM_CALL_STATE_RINGING_OUT, MM_CALL_REASON_OUTGOING_STARTED),
            "active": (MM_CALL_STATE_ACTIVE, MM_CALL_REASON_ACCEPTED),
            "terminated": (MM_CALL_STATE_TERMINATED, reason or MM_CALL_REASON_TERMINATED),
        }
        if sip_state in mapping:
            ns, nr = mapping[sip_state]
            self._set_call_state(cpath, ns, nr)

    def _on_call_get_prop(self, conn, sender, path, iface, prop):
        with self.lock:
            c = self.calls.get(path)
            if not c:
                return None
            return self._call_props(c).get(prop)

    def _on_call_method(self, conn, sender, path, iface, method, params, inv):
        with self.lock:
            c = self.calls.get(path)
        if not c:
            inv.return_dbus_error("org.freedesktop.ModemManager1.Error.Core.NotFound", "Call not found")
            return

        if method == "Start":
            if c.get("sip_call_id"):
                inv.return_value(None)
                return
            res = self.d.start_call(c["number"], from_mm1=True)
            if res.get("ok"):
                with self.lock:
                    c["sip_call_id"] = res["call_id"]
                self._set_call_state(path, MM_CALL_STATE_DIALING, MM_CALL_REASON_OUTGOING_STARTED)
                inv.return_value(None)
            else:
                self._set_call_state(path, MM_CALL_STATE_TERMINATED, MM_CALL_REASON_ERROR)
                inv.return_dbus_error("org.freedesktop.ModemManager1.Error.Core.Failed", res.get("error", "Dial failed"))
        elif method == "Accept":
            res = self.d.answer_call()
            if res.get("ok"):
                self._set_call_state(path, MM_CALL_STATE_ACTIVE, MM_CALL_REASON_ACCEPTED)
                inv.return_value(None)
            else:
                inv.return_dbus_error("org.freedesktop.ModemManager1.Error.Core.Failed", res.get("error", "Answer failed"))
        elif method == "Hangup":
            self.d.hangup_call(reject=(c["state"] == MM_CALL_STATE_RINGING_IN))
            self._set_call_state(path, MM_CALL_STATE_TERMINATED, MM_CALL_REASON_TERMINATED)
            inv.return_value(None)
        elif method == "SendDtmf":
            digit = params.unpack()[0]
            self.d.send_dtmf(digit)
            inv.return_value(None)
        else:
            inv.return_value(None)

    # ------------------------------------------------------------------
    # SMS Object Lifecycle (Synced with VolteDaemon & Chatty)
    # ------------------------------------------------------------------
    def _create_sms_obj(self, number, text, state, pdu_type, received=False, ts=None, mr=0):
        with self.lock:
            self.sms_seq += 1
            spath = f"/org/freedesktop/ModemManager1/SMS/{self.sms_seq}"
            m = {
                "path": spath,
                "number": number,
                "text": text,
                "state": state,
                "pdu_type": pdu_type,
                "ts": ts or _iso_now(),
                "mr": mr,
            }
            self.messages[spath] = m
            if self.bus:
                rids = []
                for iface in self.sms_node.interfaces:
                    rids.append(self.bus.register_object(spath, iface, self._on_sms_method, self._on_sms_get_prop, None))
                self.sms_reg[spath] = rids
            paths = list(self.messages.keys())
        if self.bus:
            self._emit_props(MODEM_PATH, "org.freedesktop.ModemManager1.Modem.Messaging", {"Messages": GLib.Variant("ao", paths)})
            self._emit(MODEM_PATH, "org.freedesktop.ModemManager1.Modem.Messaging", "Added", GLib.Variant("(ob)", (spath, received)))
        return spath

    def _remove_sms_obj(self, spath):
        with self.lock:
            if spath not in self.messages:
                return
            self.messages.pop(spath, None)
            rids = self.sms_reg.pop(spath, [])
            for rid in rids:
                try:
                    self.bus.unregister_object(rid)
                except Exception:
                    pass
            paths = list(self.messages.keys())
        if self.bus:
            self._emit_props(MODEM_PATH, "org.freedesktop.ModemManager1.Modem.Messaging", {"Messages": GLib.Variant("ao", paths)})
            self._emit(MODEM_PATH, "org.freedesktop.ModemManager1.Modem.Messaging", "Deleted", GLib.Variant("(o)", (spath,)))

    def on_sms_received(self, sender, text):
        self._create_sms_obj(sender, text, MM_SMS_STATE_RECEIVED, MM_SMS_PDU_DELIVER, received=True)

    def on_sms_sent_cli(self, dest, text):
        self._create_sms_obj(dest, text, MM_SMS_STATE_SENT, MM_SMS_PDU_SUBMIT, received=False)

    def _on_sms_get_prop(self, conn, sender, path, iface, prop):
        with self.lock:
            m = self.messages.get(path)
            if not m:
                return None
            return self._sms_props(m).get(prop)

    def _on_sms_method(self, conn, sender, path, iface, method, params, inv):
        with self.lock:
            m = self.messages.get(path)
        if not m:
            inv.return_dbus_error("org.freedesktop.ModemManager1.Error.Core.NotFound", "SMS not found")
            return

        if method == "Send":
            def _do_send():
                with self.lock:
                    m["state"] = MM_SMS_STATE_SENDING
                self._emit_props(path, "org.freedesktop.ModemManager1.Sms", {"State": GLib.Variant("u", MM_SMS_STATE_SENDING)})
                res = self.d.send_sms(m["number"], m["text"], from_mm1=True)
                if res.get("ok"):
                    mr = res["parts"][0]["mr"] if res.get("parts") else 0
                    with self.lock:
                        m["state"] = MM_SMS_STATE_SENT
                        m["mr"] = mr
                    self._emit_props(path, "org.freedesktop.ModemManager1.Sms", {
                        "State": GLib.Variant("u", MM_SMS_STATE_SENT),
                        "MessageReference": GLib.Variant("u", mr),
                    })
                    inv.return_value(None)
                else:
                    with self.lock:
                        m["state"] = MM_SMS_STATE_STORED
                    self._emit_props(path, "org.freedesktop.ModemManager1.Sms", {"State": GLib.Variant("u", MM_SMS_STATE_STORED)})
                    inv.return_dbus_error("org.freedesktop.ModemManager1.Error.Core.Failed", res.get("error", "SMS send failed"))
            threading.Thread(target=_do_send, daemon=True).start()
        elif method == "Store":
            inv.return_value(None)
        else:
            inv.return_value(None)
