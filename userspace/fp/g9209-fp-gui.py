#!/usr/bin/env python3
"""
g9209-fp-gui: Native GTK4 + libadwaita Fingerprint Manager & Live Tester.
Talks exclusively to standard system D-Bus service net.reactivated.Fprint (fprintd).
"""

import getpass
import subprocess
import sys

import dbus
import dbus.mainloop.glib
import gi

gi.require_version("Gtk", "4.0")
gi.require_version("Adw", "1")
from gi.repository import Adw, GLib, Gtk

BUS_NAME = "net.reactivated.Fprint"
MGR_PATH = "/net/reactivated/Fprint/Manager"
MGR_IFACE = "net.reactivated.Fprint.Manager"
DEV_IFACE = "net.reactivated.Fprint.Device"
PROPS_IFACE = "org.freedesktop.DBus.Properties"

FINGERS = [
    ("right-thumb", "右手拇指"),
    ("right-index-finger", "右手食指"),
    ("left-thumb", "左手拇指"),
    ("left-index-finger", "左手食指"),
    ("right-middle-finger", "右手中指"),
    ("left-middle-finger", "左手中指"),
]
FINGER_LABEL = dict(FINGERS)


class FingerprintWindow(Adw.ApplicationWindow):
    def __init__(self, app):
        super().__init__(application=app, title="G9209 指纹管理")
        self.set_default_size(420, 720)
        self.user = getpass.getuser()
        self.bus = dbus.SystemBus()
        self.dev_path = None
        self.dev = None
        self.props = None
        self.claimed = False
        self.mode = None  # None | "enroll" | "verify"
        self.enroll_stage = 0
        self.enroll_total = 10
        self.enrolled_rows = []

        self._build_ui()
        self._connect_fprintd()
        self.connect("close-request", self._on_close)

    def _build_ui(self):
        box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL)
        self.set_content(box)

        header = Adw.HeaderBar()
        btn_settings = Gtk.Button(label="系统设置")
        btn_settings.connect("clicked", self._open_gnome_settings)
        header.pack_end(btn_settings)
        box.append(header)

        scroll = Gtk.ScrolledWindow(vexpand=True)
        box.append(scroll)

        clamp = Adw.Clamp(maximum_size=520, margin_top=16, margin_bottom=24, margin_start=16, margin_end=16)
        scroll.set_child(clamp)

        content = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=18)
        clamp.set_child(content)

        # Device status banner
        self.dev_group = Adw.PreferencesGroup(title="传感器状态")
        self.dev_row = Adw.ActionRow(title="连接 fprintd 服务中…", subtitle="net.reactivated.Fprint")
        self.dev_icon = Gtk.Image.new_from_icon_name("auth-fingerprint-symbolic")
        self.dev_icon.set_pixel_size(32)
        self.dev_row.add_prefix(self.dev_icon)
        self.dev_group.add(self.dev_row)
        content.append(self.dev_group)

        # Interactive status & progress panel
        action_group = Adw.PreferencesGroup(title="实机操作与测试")
        content.append(action_group)

        status_box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=10, margin_top=12, margin_bottom=12, margin_start=12, margin_end=12)
        self.status_label = Gtk.Label(label="就绪：可录入指纹或测试识别", wrap=True, xalign=0.0)
        self.status_label.add_css_class("title-4")
        status_box.append(self.status_label)

        self.progress_bar = Gtk.ProgressBar(show_text=True)
        self.progress_bar.set_fraction(0.0)
        self.progress_bar.set_text("0%")
        status_box.append(self.progress_bar)

        # Finger selector + buttons
        finger_row = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        finger_row.append(Gtk.Label(label="选择手指："))
        self.finger_model = Gtk.StringList.new([f"{cn} ({en})" for en, cn in FINGERS])
        self.finger_drop = Gtk.DropDown(model=self.finger_model, hexpand=True)
        finger_row.append(self.finger_drop)
        status_box.append(finger_row)

        btn_row = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=10, homogeneous=True)
        self.btn_enroll = Gtk.Button(label="录入指纹")
        self.btn_enroll.add_css_class("suggested-action")
        self.btn_enroll.connect("clicked", self._on_enroll_clicked)

        self.btn_verify = Gtk.Button(label="测试识别")
        self.btn_verify.connect("clicked", self._on_verify_clicked)

        self.btn_stop = Gtk.Button(label="停止")
        self.btn_stop.add_css_class("destructive-action")
        self.btn_stop.set_sensitive(False)
        self.btn_stop.connect("clicked", self._on_stop_clicked)

        btn_row.append(self.btn_enroll)
        btn_row.append(self.btn_verify)
        btn_row.append(self.btn_stop)
        status_box.append(btn_row)

        card = Gtk.ListBox()
        card.add_css_class("boxed-list")
        card.set_selection_mode(Gtk.SelectionMode.NONE)
        card.append(status_box)
        action_group.add(card)

        # Enrolled fingers list
        self.list_group = Adw.PreferencesGroup(title=f"已录入指纹（用户：{self.user}，最多 4 枚）")
        content.append(self.list_group)

    def _open_gnome_settings(self, _btn):
        subprocess.Popen(["gnome-control-center", "system", "users"])

    def _connect_fprintd(self):
        try:
            mgr = dbus.Interface(self.bus.get_object(BUS_NAME, MGR_PATH), MGR_IFACE)
            self.dev_path = mgr.GetDefaultDevice()
            obj = self.bus.get_object(BUS_NAME, self.dev_path)
            self.dev = dbus.Interface(obj, DEV_IFACE)
            self.props = dbus.Interface(obj, PROPS_IFACE)
            name = str(self.props.Get(DEV_IFACE, "name"))
            scan_type = str(self.props.Get(DEV_IFACE, "scan-type"))
            self.dev_row.set_title(name)
            self.dev_row.set_subtitle(f"D-Bus: {self.dev_path} · 类型: {scan_type}")

            self.bus.add_signal_receiver(
                self._on_enroll_status,
                signal_name="EnrollStatus",
                dbus_interface=DEV_IFACE,
                path=self.dev_path,
            )
            self.bus.add_signal_receiver(
                self._on_verify_status,
                signal_name="VerifyStatus",
                dbus_interface=DEV_IFACE,
                path=self.dev_path,
            )
            self.bus.add_signal_receiver(
                self._on_verify_finger_selected,
                signal_name="VerifyFingerSelected",
                dbus_interface=DEV_IFACE,
                path=self.dev_path,
            )
            self.bus.add_signal_receiver(
                self._on_props_changed,
                signal_name="PropertiesChanged",
                dbus_interface=PROPS_IFACE,
                path=self.dev_path,
            )
            self._refresh_enrolled()
        except Exception as e:
            self.dev_row.set_title("无法连接指纹服务")
            self.dev_row.set_subtitle(str(e))
            self.btn_enroll.set_sensitive(False)
            self.btn_verify.set_sensitive(False)

    def _refresh_enrolled(self):
        for r in self.enrolled_rows:
            self.list_group.remove(r)
        self.enrolled_rows.clear()

        fingers = []
        try:
            fingers = [str(f) for f in self.dev.ListEnrolledFingers(self.user)]
        except dbus.DBusException as e:
            if "NoEnrolledPrints" not in str(e):
                self._set_status(f"查询失败：{e}")

        if not fingers:
            row = Adw.ActionRow(title="尚未录入指纹", subtitle="点击上方「录入指纹」并在 Home 键上反复按压")
            self.list_group.add(row)
            self.enrolled_rows.append(row)
            self.btn_verify.set_sensitive(False)
        else:
            self.btn_verify.set_sensitive(self.mode is None)
            for f in fingers:
                row = Adw.ActionRow(title=FINGER_LABEL.get(f, f), subtitle=f)
                del_btn = Gtk.Button(icon_name="user-trash-symbolic", valign=Gtk.Align.CENTER)
                del_btn.add_css_class("flat")
                del_btn.connect("clicked", self._on_delete_finger, f)
                row.add_suffix(del_btn)
                self.list_group.add(row)
                self.enrolled_rows.append(row)

    def _set_status(self, text):
        self.status_label.set_label(text)

    def _set_busy(self, busy):
        self.btn_enroll.set_sensitive(not busy)
        self.btn_verify.set_sensitive(not busy)
        self.finger_drop.set_sensitive(not busy)
        self.btn_stop.set_sensitive(busy)

    def _ensure_claimed(self):
        if not self.claimed:
            self.dev.Claim(self.user)
            self.claimed = True
            stages = int(self.props.Get(DEV_IFACE, "num-enroll-stages"))
            if stages > 0:
                self.enroll_total = stages

    def _release_if_claimed(self):
        if self.claimed:
            try:
                if self.mode == "enroll":
                    self.dev.EnrollStop()
                elif self.mode == "verify":
                    self.dev.VerifyStop()
            except Exception:
                pass
            try:
                self.dev.Release()
            except Exception:
                pass
            self.claimed = False
            self.mode = None

    def _on_enroll_clicked(self, _btn):
        idx = self.finger_drop.get_selected()
        finger_en, finger_cn = FINGERS[idx]
        try:
            self._ensure_claimed()
            self.mode = "enroll"
            self.enroll_stage = 0
            self.progress_bar.set_fraction(0.0)
            self.progress_bar.set_text("0%")
            self._set_busy(True)
            self._set_status(f"正在录入【{finger_cn}】：请将手指轻放在 Home 键上…")
            self.dev.EnrollStart(finger_en)
        except Exception as e:
            self._set_status(f"启动录入失败：{e}")
            self._release_if_claimed()
            self._set_busy(False)

    def _on_verify_clicked(self, _btn):
        try:
            self._ensure_claimed()
            self.mode = "verify"
            self.progress_bar.set_fraction(0.0)
            self.progress_bar.set_text("等待按压…")
            self._set_busy(True)
            self._set_status("等待识别：请将任意已录入（或未录入）的手指放在 Home 键上…")
            self.dev.VerifyStart("any")
        except Exception as e:
            self._set_status(f"启动识别失败：{e}")
            self._release_if_claimed()
            self._set_busy(False)

    def _on_stop_clicked(self, _btn):
        self._release_if_claimed()
        self._set_busy(False)
        self._set_status("已取消操作")
        self._refresh_enrolled()

    def _on_delete_finger(self, _btn, finger_en):
        try:
            self._ensure_claimed()
            self.dev.DeleteEnrolledFinger(finger_en)
            self._release_if_claimed()
            self._set_status(f"已删除：{FINGER_LABEL.get(finger_en, finger_en)}")
            self._refresh_enrolled()
        except Exception as e:
            self._set_status(f"删除失败：{e}")
            self._release_if_claimed()

    def _on_props_changed(self, iface, changed, _invalidated):
        if iface != DEV_IFACE or self.mode is None:
            return
        if "finger-present" in changed:
            if bool(changed["finger-present"]):
                self._set_status("检测到手指，正在采集（请稍稳）…")
            elif self.mode == "enroll":
                self._set_status("采集完成，请抬起手指后再次轻放…")

    def _on_enroll_status(self, result, done):
        res = str(result)
        is_done = bool(done)
        if res == "enroll-stage-passed":
            self.enroll_stage = min(self.enroll_total, self.enroll_stage + 1)
            frac = self.enroll_stage / float(self.enroll_total)
            self.progress_bar.set_fraction(frac)
            self.progress_bar.set_text(f"{int(frac * 100)}%")
            self._set_status(f"采集成功 ({self.enroll_stage}/{self.enroll_total})，请抬起后换微调角度继续按压…")
        elif res in ("enroll-retry-scan", "enroll-finger-not-centered", "enroll-too-fast"):
            self._set_status("图像不够完整，请抬起后重新放稳 Home 键…")
        elif res == "enroll-completed":
            self.progress_bar.set_fraction(1.0)
            self.progress_bar.set_text("100% 完成")
            self._set_status("✓ 指纹录入成功！现在可以点击「测试识别」验证。")
        elif res == "enroll-data-full":
            self._set_status("✗ 已达传感器上限（最多 4 枚），请先删除旧指纹。")
        else:
            self._set_status(f"✗ 录入结束：{res}")

        if is_done:
            self._release_if_claimed()
            self._set_busy(False)
            self._refresh_enrolled()

    def _on_verify_finger_selected(self, finger_name):
        f = str(finger_name)
        if f != "any":
            self._last_matched_finger = FINGER_LABEL.get(f, f)

    def _on_verify_status(self, result, done):
        res = str(result)
        is_done = bool(done)
        if res == "verify-match":
            who = getattr(self, "_last_matched_finger", "已录入指纹")
            self.progress_bar.set_fraction(1.0)
            self.progress_bar.set_text("匹配成功")
            self._set_status(f"✓ 识别成功！匹配手指：{who}")
        elif res == "verify-no-match":
            self.progress_bar.set_fraction(0.0)
            self.progress_bar.set_text("未匹配")
            self._set_status("✗ 指纹不匹配（请换已录入的手指重试）")
        else:
            self._set_status(f"识别状态：{res}")

        if is_done:
            self._last_matched_finger = None
            self._release_if_claimed()
            self._set_busy(False)
            self._refresh_enrolled()

    def _on_close(self, _win):
        self._release_if_claimed()
        return False


class FingerprintApp(Adw.Application):
    def __init__(self):
        super().__init__(application_id="org.g9209.FingerprintManager")

    def do_activate(self):
        win = self.props.active_window
        if not win:
            win = FingerprintWindow(self)
        win.present()


def main():
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    app = FingerprintApp()
    sys.exit(app.run(sys.argv))


if __name__ == "__main__":
    main()
