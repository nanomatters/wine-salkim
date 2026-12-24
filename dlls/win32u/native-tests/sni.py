#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Check Wine's tray item with a private watcher.

Run under a test display with dbus-run-session -- python3 sni.py /path/to/wine
"""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile
import time
import xml.etree.ElementTree as ET

from gi.repository import Gio, GLib


probe = r"""
#define UNICODE
#include <windows.h>
#include <shellapi.h>

static LRESULT CALLBACK proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    if (msg == WM_TIMER) PostQuitMessage(2);
    if (msg == WM_APP && lparam == WM_LBUTTONUP) PostQuitMessage(0);
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

int main(void)
{
    WNDCLASSW cls = { .lpfnWndProc = proc, .lpszClassName = L"Tray", .hInstance = GetModuleHandleW(NULL) };
    NOTIFYICONDATAW icon = { .cbSize = sizeof(icon), .uID = 1, .uCallbackMessage = WM_APP,
                             .uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE, .szTip = L"Tray test" };
    MSG msg;

    if (!RegisterClassW(&cls)) return 1;
    icon.hWnd = CreateWindowW(cls.lpszClassName, NULL, WS_POPUP, 0, 0, 1, 1, NULL, NULL, cls.hInstance, NULL);
    icon.hIcon = LoadIconW(NULL, IDI_INFORMATION);
    if (!icon.hWnd || !icon.hIcon || !Shell_NotifyIconW(NIM_ADD, &icon)) return 1;
    SetTimer(icon.hWnd, 1, 10000, NULL);
    while (GetMessageW(&msg, NULL, 0, 0) > 0) DispatchMessageW(&msg);
    if (!Shell_NotifyIconW(NIM_DELETE, &icon)) return 1;
    return msg.wParam;
}
"""

item = "org.kde.StatusNotifierItem"
properties = "org.freedesktop.DBus.Properties"
watcher = Gio.DBusNodeInfo.new_for_xml("""
<node><interface name="org.kde.StatusNotifierWatcher">
  <method name="RegisterStatusNotifierItem"><arg type="s" direction="in"/></method>
</interface></node>
""").interfaces[0]


def check_item(bus, destination):
    def call(interface, method, args=None):
        return bus.call_sync(destination, "/StatusNotifierItem", interface, method, args,
                             None, Gio.DBusCallFlags.NONE, 3000, None)

    def expect_error(method, args, error):
        try:
            call(properties, method, args)
        except GLib.Error as exc:
            assert Gio.DBusError.get_remote_error(exc) == "org.freedesktop.DBus.Error." + error, exc
        else:
            raise AssertionError(f"{method} {args} succeeded")

    xml = call("org.freedesktop.DBus.Introspectable", "Introspect").unpack()[0]
    interface = ET.fromstring(xml).find(f"interface[@name='{item}']")
    declared = {p.get("name"): p.get("type") for p in interface.findall("property")}
    values = call(properties, "GetAll", GLib.Variant("(s)", (item,))).get_child_value(0)
    data = values.unpack()
    assert declared.keys() == data.keys(), declared.keys() ^ data.keys()
    assert declared["WindowId"] == "i" and data["WindowId"] == 0
    for name in ("OverlayIconPixmap", "AttentionIconPixmap"):
        assert declared.get(name) == "a(iiay)" and data[name] == [], name
    for name in ("IconName", "IconThemePath", "OverlayIconName", "AttentionIconName", "AttentionMovieName"):
        assert declared[name] == "s" and data[name] == "", name
    width, height, pixels = data["IconPixmap"][0]
    assert width > 0 and height > 0 and len(pixels) == width * height * 4
    assert data["ToolTip"] == ("", [], "Tray test", "")
    assert declared["Menu"] == "o" and data["Menu"] == "/NO_DBUSMENU"
    assert data["ItemIsMenu"] is False
    assert data["Title"] == "Tray test" and data["Status"] == "Active"
    for name, signature in declared.items():
        value = call(properties, "Get", GLib.Variant("(ss)", (item, name))).get_child_value(0).get_variant()
        assert value.get_type_string() == signature, name
        assert value.equal(values.lookup_value(name, None)), name
    assert call(properties, "GetAll", GLib.Variant("(s)", ("",))).get_child_value(0).equal(values)
    for standard in (properties, "org.freedesktop.DBus.Introspectable"):
        assert call(properties, "GetAll", GLib.Variant("(s)", (standard,))).unpack() == ({},)
        expect_error("Get", GLib.Variant("(ss)", (standard, "Title")), "UnknownProperty")
    expect_error("Get", GLib.Variant("(ss)", (item, "MissingIconPixmap")), "UnknownProperty")
    expect_error("Get", GLib.Variant("(s)", (item,)), "InvalidArgs")
    expect_error("GetAll", GLib.Variant("(ss)", (item, "Title")), "InvalidArgs")
    expect_error("GetAll", GLib.Variant("(s)", ("org.example.Missing",)), "UnknownInterface")
    call(item, "Activate", GLib.Variant("(ii)", (1, 1)))


def register(bus, sender, path, interface, method, args, invocation):
    pending.append(args.unpack()[0])
    invocation.return_value(None)


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("wine", type=Path)
parser.add_argument("--cc", default="x86_64-w64-mingw32-gcc")
args = parser.parse_args()
bus = Gio.bus_get_sync(Gio.BusType.SESSION)
pending = []
bus.register_object("/StatusNotifierWatcher", watcher, register)
owner = bus.call_sync("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                      "RequestName", GLib.Variant("(su)", (watcher.name, 4)), None, 0, 3000, None)
if owner.unpack()[0] != 1:
    raise RuntimeError("Run this test in a private dbus-run-session")

with tempfile.TemporaryDirectory(prefix="sni-") as tmp:
    exe = Path(tmp) / "tray.exe"
    subprocess.run([args.cc, "-Wall", "-Werror", "-x", "c", "-", "-o", exe, "-lshell32"],
                   input=probe, text=True, check=True)
    env = dict(os.environ, WINEPREFIX=str(Path(tmp) / "prefix"),
               WINEDLLOVERRIDES="winemenubuilder.exe,mscoree,mshtml=")
    try:
        with subprocess.Popen([args.wine, exe], env=env) as process:
            deadline = time.monotonic() + 40
            while not pending and process.poll() is None and time.monotonic() < deadline:
                GLib.MainContext.default().iteration(False)
                time.sleep(0.01)
            assert pending, "Tray icon did not register"
            check_item(bus, pending[0])
            assert process.wait(timeout=15) == 0, "Tray activation failed"
    finally:
        subprocess.run([args.wine.with_name("wineserver"), "-w"], env=env, timeout=30, check=True)
