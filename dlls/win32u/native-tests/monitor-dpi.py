#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Exercise GetDpiForMonitor on a private X display with a fractional mode ratio."""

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

int main(void)
{
    DEVMODEW mode = {.dmSize = sizeof(mode)};
    int failed;

    if (SetProcessDpiAwareness(PROCESS_PER_MONITOR_DPI_AWARE) != S_OK) return 2;
    mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
    mode.dmPelsWidth = 3440;
    mode.dmPelsHeight = 1440;
    if (ChangeDisplaySettingsW(&mode, CDS_FULLSCREEN) != DISP_CHANGE_SUCCESSFUL) return 3;

    /* At 96 DPI, 3840/3440 and 1600/1440 give 4608/43 and 320/3 respectively. */
    failed = check_dpi(MDT_EFFECTIVE_DPI, 96, 96);
    failed |= check_dpi(MDT_ANGULAR_DPI, 107, 107);
    failed |= check_dpi(MDT_RAW_DPI, 107, 107);
    ChangeDisplaySettingsW(NULL, 0);
    return failed;
}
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
    subprocess.run(["xvfb-run", "-a", "-s", "-screen 0 3840x1600x24 -noreset -nolisten tcp",
                    "sh", "-c", '"$1" "$2"; status=$?; "$3" -w; exit "$status"', "probe",
                    args.wine, exe, args.wine.with_name("wineserver")], env=env, check=True, timeout=90)
