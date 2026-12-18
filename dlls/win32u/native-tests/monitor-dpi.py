#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Exercise GetDpiForMonitor with virtual modes and EDIDs on a private X display."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile


probe = r"""
#define _WIN32_WINNT 0x0a00
#include <windows.h>
#include <shellscalingapi.h>
#include <stdio.h>
#include <stdlib.h>

static int check_dpi(MONITOR_DPI_TYPE type, UINT expected_x, UINT expected_y)
{
    HMONITOR monitor = MonitorFromPoint((POINT){0, 0}, MONITOR_DEFAULTTOPRIMARY);
    UINT x = 0, y = 0;
    HRESULT hr = GetDpiForMonitor(monitor, type, &x, &y);

    if (hr == S_OK && x == expected_x && y == expected_y) return 0;
    fprintf(stderr, "DPI type %u returned %#lx, %ux%u, expected %ux%u\n",
            type, (long)hr, x, y, expected_x, expected_y);
    return 1;
}

static int check_virtual_mode(DWORD width, DWORD height)
{
    DEVMODEW mode = {.dmSize = sizeof(mode)}, current = {.dmSize = sizeof(current)};
    DWORD i;

    for (i = 0; EnumDisplaySettingsW(NULL, i, &mode); ++i)
    {
        if (mode.dmPelsWidth != width || mode.dmPelsHeight != height || mode.dmBitsPerPel != 32)
            continue;
        if (mode.dmFields & DM_DISPLAYFIXEDOUTPUT) return 1;
        if (ChangeDisplaySettingsW(&mode, CDS_FULLSCREEN)) return 1;
        if (!EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &current) ||
            current.dmPelsWidth != width || current.dmPelsHeight != height ||
            (current.dmFields & DM_DISPLAYFIXEDOUTPUT)) return 1;
        mode.dmFields |= DM_DISPLAYFIXEDOUTPUT;
        mode.dmDisplayFixedOutput = DMDFO_STRETCH;
        if (ChangeDisplaySettingsW(&mode, CDS_FULLSCREEN)) return 1;
        return !EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &current) ||
               !(current.dmFields & DM_DISPLAYFIXEDOUTPUT) || current.dmDisplayFixedOutput != DMDFO_STRETCH;
    }
    return 1;
}

int main(int argc, char **argv)
{
    static const SIZE sizes[] = {{2048, 1536}, {1152, 864}, {856, 480}, {960, 720}, {2048, 1536}};
    DEVMODEW mode = {.dmSize = sizeof(mode)};
    UINT x, y, dpi, i;
    int failed;

    if (argc != 4) return 2;
    x = atoi(argv[1]);
    y = atoi(argv[2]);
    dpi = atoi(argv[3]);
    if (SetProcessDpiAwareness(PROCESS_PER_MONITOR_DPI_AWARE) != S_OK) return 2;
    failed = check_dpi(MDT_EFFECTIVE_DPI, dpi, dpi);
    failed |= check_dpi(MDT_RAW_DPI, x ? x : dpi, y ? y : dpi);
    if (x && y)
    {
        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_UNAWARE);
        failed |= check_dpi(MDT_EFFECTIVE_DPI, 96, 96);
        failed |= check_dpi(MDT_RAW_DPI, MulDiv(x, 96, dpi), MulDiv(y, 96, dpi));
        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_SYSTEM_AWARE);
        failed |= check_dpi(MDT_RAW_DPI, x, y);
        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    }

    mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
    mode.dmPelsWidth = 3440;
    mode.dmPelsHeight = 1440;
    if (ChangeDisplaySettingsW(&mode, CDS_FULLSCREEN) != DISP_CHANGE_SUCCESSFUL) return 3;

    /* At 96 DPI, 3840/3440 and 1600/1440 give 4608/43 and 320/3 respectively. */
    failed |= check_dpi(MDT_EFFECTIVE_DPI, dpi, dpi);
    failed |= check_dpi(MDT_ANGULAR_DPI, x ? x : 107, y ? y : 107);
    failed |= check_dpi(MDT_RAW_DPI, x ? x : 107, y ? y : 107);
    for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i)
    {
        if (check_virtual_mode(sizes[i].cx, sizes[i].cy))
        {
            fprintf(stderr, "%ldx%ld mode selection or scaling failed\n", sizes[i].cx, sizes[i].cy);
            failed = 1;
        }
    }
    ChangeDisplaySettingsW(NULL, 0);
    return failed;
}
"""


def make_edid(width_cm, height_cm, width_mm=0, height_mm=0):
    data = bytearray(128)
    data[:10] = bytes.fromhex("00 ff ff ff ff ff ff 00 5d 84")
    data[18:23] = bytes((1, 4, 0xa0, width_cm, height_cm))
    # 3840x1600 preferred timing. The size fields share a byte for their high bits.
    data[54:62] = bytes.fromhex("3c 9b 00 a0 f0 40 2e 60")
    data[66:69] = bytes((width_mm & 255, height_mm & 255, (width_mm >> 8) << 4 | (height_mm >> 8)))
    data[127] = -sum(data) & 255
    return data


run = r"""
wine=$1
server=$2
dpi=$3
shift 3
if [ -n "$EDID" ]; then
    xprop -root -f GAMESCOPE_DISPLAY_EDID_PATH 8u -set GAMESCOPE_DISPLAY_EDID_PATH "$EDID" || exit 1
fi
if [ "$dpi" != 96 ]; then
    "$wine" reg add 'HKCU\Control Panel\Desktop' /v LogPixels /t REG_DWORD /d "$dpi" /f || exit 1
    "$server" -w || exit 1
fi
"$wine" "$@" "$dpi"
status=$?
"$server" -w || exit 1
exit "$status"
"""

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("wine", type=Path, help="path to the Wine loader to test")
parser.add_argument("--cc", default="x86_64-w64-mingw32-gcc")
args = parser.parse_args()

with tempfile.TemporaryDirectory(prefix="monitor-dpi-") as tmp:
    exe = Path(tmp) / "probe.exe"
    subprocess.run([args.cc, "-Wall", "-Werror", "-x", "c", "-", "-o", exe, "-lshcore"],
                   input=probe, text=True, check=True)
    env = dict(os.environ, WINEPREFIX=str(Path(tmp) / "prefix"), WINE_GRAPHICS_DRIVER="x11",
               WINEDLLOVERRIDES="winemenubuilder.exe,mscoree,mshtml=", WINEDEBUG="-all")
    env.pop("WAYLAND_DISPLAY", None)
    invalid = make_edid(88, 37)
    invalid[127] ^= 1
    for edid, x, y, dpi in ((None, 0, 0, 96),
                            (invalid, 0, 0, 96),
                            (make_edid(88, 0), 0, 0, 96),  # Aspect ratio only.
                            (make_edid(88, 37), 111, 110, 96),
                            (make_edid(88, 37, 880, 367), 111, 111, 96),
                            (make_edid(44, 18, 440, 184), 222, 221, 96),
                            (make_edid(18, 44, 184, 440), 222, 221, 96),  # Rotated panel.
                            (make_edid(88, 37, 880, 367), 111, 111, 144)):
        env["EDID"] = ""
        if edid:
            path = Path(tmp) / "edid.bin"
            path.write_bytes(edid)
            env["EDID"] = str(path)
        subprocess.run(["xvfb-run", "-a", "-s", "-screen 0 3840x1600x24 -noreset -nolisten tcp",
                        "sh", "-c", run, "probe", args.wine, args.wine.with_name("wineserver"),
                        str(dpi), exe, str(x), str(y)], env=env, check=True, timeout=90)
