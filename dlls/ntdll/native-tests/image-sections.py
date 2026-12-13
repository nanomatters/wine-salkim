#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Check actual backing and alignment of unaligned PE sections on Linux with executable memfds."""

import argparse
from contextlib import ExitStack
import os
from pathlib import Path
import select
import subprocess
import tempfile


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("wine", help="path to the Wine loader to test")
parser.add_argument("prefix", type=Path, help="dedicated test prefix")
parser.add_argument("--cc", default="x86_64-w64-mingw32-gcc")
parser.add_argument("--first", choices=("anonymous", "shared"), help="expected backing of the first loader")
args = parser.parse_args()
env = dict(os.environ, WINEPREFIX=str(args.prefix.resolve()), WINEDEBUG="-all")

loader = r"""
#include <windows.h>
#include <stdio.h>

int main(int argc, char **argv)
{
    HANDLE file, mapping;
    BYTE *base;
    IMAGE_NT_HEADERS *nt;
    IMAGE_SECTION_HEADER *sec;

    if (argc > 2 && !VirtualAlloc((void *)0x50000000, 4096, MEM_RESERVE, PAGE_NOACCESS)) return 1;
    file = CreateFileA(argv[1], GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (file == INVALID_HANDLE_VALUE) return 1;
    mapping = CreateFileMappingW(file, NULL, PAGE_READONLY | SEC_IMAGE, 0, 0, NULL);
    if (!mapping) return 2;
    base = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
    if (!base) return 3;
    nt = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    sec = IMAGE_FIRST_SECTION(nt);
    if (!(sec->PointerToRawData & 4095) || sec->SizeOfRawData < 0x400000) return 4;
    if (base[sec->VirtualAddress] != 42) return 5;
    printf("%p\n", base + sec->VirtualAddress);
    fflush(stdout);
    getchar();
    return 0;
}
"""


def load(stack, folder, *options):
    path = "Z:" + str(folder / "section.dll").replace("/", "\\")
    p = stack.enter_context(subprocess.Popen([args.wine, str(folder / "loader.exe"), path, *options],
                                            env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE))
    if not select.select([p.stdout], [], [], 30)[0]:
        p.kill()
        raise SystemExit("loader timed out")
    line = p.stdout.readline()
    if not line:
        raise SystemExit(f"loader failed with exit code {p.wait()}")
    return int(line, 16)


def backing(maps, addresses):
    for row in maps.splitlines():
        region, perms, offset, dev, inode, *_ = row.split()
        addr = int(region.split("-")[0], 16)
        if addr not in addresses:
            continue
        if inode == "0" and perms.endswith("p"):
            return addr, None
        if "memfd:wine-image" not in row or not perms.endswith("p"):
            raise SystemExit(f"expected a private mapping of the shared copy, got {row}")
        return addr, (dev, inode, int(offset, 16))
    raise SystemExit("missing section mapping")


def mapped_views(folder, addresses):
    # A WoW64 loader can launch the probe via start.exe. Find the processes
    # by the unique path of the test image.
    views = {}
    for path in Path("/proc").glob("[0-9]*/maps"):
        try:
            if (path.parent / "comm").read_text().strip() != "loader.exe":
                continue
            maps = path.read_text()
        except OSError:
            continue
        if str(folder / "section.dll") in maps:
            addr, info = backing(maps, addresses)
            views[addr] = info
    if views.keys() != addresses:
        raise SystemExit(f"expected images at {addresses}, got {views}")
    return views


subprocess.run([args.wine, "cmd", "/c", "exit 0"], env=env, check=True, timeout=120)
with tempfile.TemporaryDirectory() as tmp, ExitStack() as stack:
    folder = Path(tmp)
    cc = [args.cc, "-x", "c", "-", "-o"]
    subprocess.run([*cc, folder / "section.dll", "-shared", "-nostdlib",
                    "-Wl,--entry,0,--disable-dynamicbase,--image-base,0x50000000,--file-alignment,512"],
                   input=b"__declspec(dllexport) const unsigned char data[0x400200] = {42};", check=True)
    subprocess.run([*cc, folder / "loader.exe"], input=loader.encode(), check=True)

    # Only the initial loader may use anonymous pages. Keep it alive until
    # the next process has mapped the same image.
    with ExitStack() as initial:
        addr = load(initial, folder)
        original = mapped_views(folder, {addr})[addr]
        mode = "anonymous" if original is None else "shared"
        if args.first and mode != args.first:
            raise SystemExit(f"expected {args.first} first mapping, got {mode}")
        first = load(stack, folder)

    second = load(stack, folder, "reserve")
    if first == second:
        raise SystemExit("expected different mapping addresses")
    views = mapped_views(folder, {first, second})
    if views[first] is None or (original and original != views[first]):
        raise SystemExit(f"second loader failed to share the image: {original}, {views[first]}")
    if (first - views[first][2]) % (2 * 1024 * 1024):
        raise SystemExit("the first mapping cannot use 2 MiB pages")
    if views[first] != views[second]:
        raise SystemExit(f"loaders used different backing: {views}")
print(f"Initial mapping {mode}, subsequent loaders shared the same file and offset")
