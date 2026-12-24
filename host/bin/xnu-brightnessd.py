#!/usr/bin/env python3
"""Host-side bidirectional screen brightness bridge for xnulinux.

Bridges KDE Plasma 6 org.kde.ScreenBrightness (internal panel) with the
macOS guest xnu-brightness-agent over UDP 192.168.77.1:47131 (XBR1).
"""

import os
import signal
import socket
import struct
import sys
import time
from gi.repository import Gio, GLib
try:
    from gi.repository import GLibUnix
except ImportError:
    GLibUnix = None

BIND_HOST = os.environ.get("XNU_BRIGHTNESS_HOST", "192.168.77.1")
BIND_PORT = int(os.environ.get("XNU_BRIGHTNESS_PORT", "47131"))

XBR_MAGIC = b"XBR1"
XBR_TYPE_HELLO = 1
XBR_TYPE_SET = 2
XBR_FMT = "<4sBBHI"
XBR_SIZE = struct.calcsize(XBR_FMT)

SOURCE_CTX = "xnu-brightnessd"
DBUS_NAME = "org.kde.ScreenBrightness"
DBUS_ROOT = "/org/kde/ScreenBrightness"
DBUS_ROOT_IFACE = "org.kde.ScreenBrightness"
DBUS_DISP_IFACE = "org.kde.ScreenBrightness.Display"
# PowerDevil ScreenBrightnessController::IndicatorHint::SuppressIndicator = 1
SET_FLAGS_SUPPRESS_OSD = 1


def log(msg: str) -> None:
    print(f"xnu-brightnessd: {msg}", flush=True)


class BrightnessBridge:
    def __init__(self) -> None:
        self.bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.setblocking(False)
        self.peer = None
        self.tx_seq = 0
        self.display_name = None
        self.max_brightness = 10000
        self.cur_brightness = None
        self.last_guest_apply_ts = 0.0
        self.last_guest_level = -1

    def bind_socket(self) -> None:
        while True:
            try:
                self.sock.bind((BIND_HOST, BIND_PORT))
                log(f"listening on {BIND_HOST}:{BIND_PORT}")
                return
            except OSError as e:
                log(f"waiting for {BIND_HOST}:{BIND_PORT} ({e})")
                time.sleep(1.0)

    def _get_prop(self, path: str, iface: str, prop: str):
        res = self.bus.call_sync(
            DBUS_NAME,
            path,
            "org.freedesktop.DBus.Properties",
            "Get",
            GLib.Variant("(ss)", (iface, prop)),
            GLib.VariantType("(v)"),
            Gio.DBusCallFlags.NONE,
            2000,
            None,
        )
        return res.unpack()[0]

    def discover_display(self) -> bool:
        try:
            names = self._get_prop(DBUS_ROOT, DBUS_ROOT_IFACE, "DisplaysDBusNames")
        except Exception as e:
            log(f"failed to list displays: {e}")
            return False
        chosen = None
        for d in names:
            path = f"{DBUS_ROOT}/{d}"
            try:
                is_internal = bool(self._get_prop(path, DBUS_DISP_IFACE, "IsInternal"))
                max_b = int(self._get_prop(path, DBUS_DISP_IFACE, "MaxBrightness"))
                cur_b = int(self._get_prop(path, DBUS_DISP_IFACE, "Brightness"))
                if is_internal or chosen is None:
                    chosen = (d, max_b, cur_b)
                    if is_internal:
                        break
            except Exception:
                continue
        if not chosen:
            log("no controllable display found")
            return False
        self.display_name, self.max_brightness, self.cur_brightness = chosen
        if self.max_brightness <= 0:
            self.max_brightness = 10000
        log(f"bound to display={self.display_name} brightness={self.cur_brightness}/{self.max_brightness}")
        return True

    def brightness_to_level(self, raw: int) -> int:
        if self.max_brightness <= 0:
            return 0
        lvl = int(round(raw * 10000.0 / self.max_brightness))
        return max(0, min(10000, lvl))

    def level_to_brightness(self, level: int) -> int:
        level = max(0, min(10000, level))
        return int(round(level * self.max_brightness / 10000.0))

    def send_level_to_guest(self, level: int) -> None:
        if not self.peer:
            return
        self.tx_seq = (self.tx_seq + 1) & 0xFFFFFFFF
        pkt = struct.pack(XBR_FMT, XBR_MAGIC, XBR_TYPE_SET, 0, max(0, min(10000, level)), self.tx_seq)
        try:
            self.sock.sendto(pkt, self.peer)
        except OSError as e:
            log(f"udp send failed: {e}")

    def apply_guest_level(self, level: int) -> None:
        if not self.display_name and not self.discover_display():
            return
        target = self.level_to_brightness(level)
        if self.cur_brightness == target:
            return
        path = f"{DBUS_ROOT}/{self.display_name}"
        self.last_guest_apply_ts = time.monotonic()
        self.last_guest_level = level
        try:
            self.bus.call_sync(
                DBUS_NAME,
                path,
                DBUS_DISP_IFACE,
                "SetBrightnessWithContext",
                GLib.Variant("(ius)", (target, SET_FLAGS_SUPPRESS_OSD, SOURCE_CTX)),
                None,
                Gio.DBusCallFlags.NONE,
                2000,
                None,
            )
            self.cur_brightness = target
        except Exception as e:
            log(f"SetBrightnessWithContext({target}) failed: {e}; rediscovering")
            self.display_name = None
            if self.discover_display():
                try:
                    path = f"{DBUS_ROOT}/{self.display_name}"
                    target = self.level_to_brightness(level)
                    self.bus.call_sync(
                        DBUS_NAME,
                        path,
                        DBUS_DISP_IFACE,
                        "SetBrightnessWithContext",
                        GLib.Variant("(ius)", (target, SET_FLAGS_SUPPRESS_OSD, SOURCE_CTX)),
                        None,
                        Gio.DBusCallFlags.NONE,
                        2000,
                        None,
                    )
                    self.cur_brightness = target
                except Exception as e2:
                    log(f"retry failed: {e2}")

    def on_dbus_signal(self, _conn, _sender, _path, _iface, signal_name, params) -> None:
        if signal_name in ("DisplayAdded", "DisplayRemoved"):
            self.discover_display()
            if self.cur_brightness is not None:
                self.send_level_to_guest(self.brightness_to_level(self.cur_brightness))
            return
        if signal_name == "BrightnessRangeChanged":
            dname, max_b, cur_b = params.unpack()
            if dname == self.display_name:
                self.max_brightness = max(1, int(max_b))
                self.cur_brightness = int(cur_b)
                self.send_level_to_guest(self.brightness_to_level(self.cur_brightness))
            return
        if signal_name == "BrightnessChanged":
            dname, raw_b, _client, ctx = params.unpack()
            if not self.display_name:
                self.discover_display()
            if dname != self.display_name:
                return
            self.cur_brightness = int(raw_b)
            if ctx == SOURCE_CTX:
                return
            lvl = self.brightness_to_level(self.cur_brightness)
            # Extra safety against race if a client doesn't preserve context
            if (time.monotonic() - self.last_guest_apply_ts) < 0.15 and abs(lvl - self.last_guest_level) <= 10:
                return
            self.send_level_to_guest(lvl)

    def on_udp_readable(self, _fd, _cond) -> bool:
        while True:
            try:
                data, addr = self.sock.recvfrom(256)
            except BlockingIOError:
                break
            except OSError:
                break
            if len(data) < XBR_SIZE:
                continue
            magic, ptype, _flags, level, _seq = struct.unpack_from(XBR_FMT, data, 0)
            if magic != XBR_MAGIC:
                continue
            self.peer = addr
            if ptype == XBR_TYPE_HELLO:
                if not self.display_name:
                    self.discover_display()
                if self.cur_brightness is None and self.display_name:
                    try:
                        self.cur_brightness = int(
                            self._get_prop(f"{DBUS_ROOT}/{self.display_name}", DBUS_DISP_IFACE, "Brightness")
                        )
                    except Exception:
                        pass
                if self.cur_brightness is not None:
                    self.send_level_to_guest(self.brightness_to_level(self.cur_brightness))
            elif ptype == XBR_TYPE_SET:
                self.apply_guest_level(level)
        return True

    def run(self) -> None:
        self.bind_socket()
        self.discover_display()
        self.bus.signal_subscribe(
            DBUS_NAME,
            DBUS_ROOT_IFACE,
            None,
            DBUS_ROOT,
            None,
            Gio.DBusSignalFlags.NONE,
            self.on_dbus_signal,
        )
        GLib.io_add_watch(self.sock.fileno(), GLib.IO_IN, self.on_udp_readable)
        loop = GLib.MainLoop()
        add_sig = GLibUnix.signal_add if (GLibUnix and hasattr(GLibUnix, "signal_add")) else GLib.unix_signal_add
        for sig in (signal.SIGINT, signal.SIGTERM):
            add_sig(GLib.PRIORITY_DEFAULT, sig, lambda: (loop.quit(), False)[1])
        loop.run()


if __name__ == "__main__":
    BrightnessBridge().run()
