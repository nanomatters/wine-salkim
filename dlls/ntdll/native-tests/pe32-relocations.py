#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Check sharing and copy-on-write of relocated PE32 DLL pages on Linux."""

import argparse
from contextlib import ExitStack
import os
from pathlib import Path
import re
import select
import subprocess
import tempfile


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("wine", help="path to the Wine loader to test")
parser.add_argument("prefix", type=Path, help="dedicated WoW64 or 32-bit test prefix")
parser.add_argument("--cc", default="i686-w64-mingw32-gcc")
args = parser.parse_args()
env = dict(os.environ, WINEPREFIX=str(args.prefix.resolve()), WINEDEBUG="-all")

# One IMAGE_REL_BASED_HIGHLOW fixup on every 4 KiB page of .rdata.
dll = r"""
__declspec(dllexport) const void *const pages[1024][1024] = {[0 ... 1023] = {pages}};
"""

loader = r"""
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    void *reserve = argc > 2 ? (void *)strtoul(argv[2], NULL, 16) : NULL;
    IMAGE_NT_HEADERS *nt;
    IMAGE_SECTION_HEADER *sec;
    void *volatile *pages;
    HMODULE base;
    DWORD old;
    int i, cmd;

    if (reserve && !VirtualAlloc(reserve, 4096, MEM_RESERVE, PAGE_NOACCESS)) return 1;
    if (!(base = LoadLibraryA(argv[1]))) return 2;
    nt = (IMAGE_NT_HEADERS *)((BYTE *)base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    sec = IMAGE_FIRST_SECTION(nt);
    if (nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC ||
        !(nt->OptionalHeader.DllCharacteristics & IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE) ||
        nt->OptionalHeader.ImageBase == 0x50000000 ||
        nt->OptionalHeader.ImageBase != (DWORD)(reserve ? reserve : base)) return 3;
    pages = (void *)GetProcAddress(base, "pages");
    if ((BYTE *)pages != (BYTE *)base + sec->VirtualAddress ||
        !(sec->PointerToRawData & 4095) || sec->SizeOfRawData < 0x400000 ||
        (sec->Characteristics & IMAGE_SCN_MEM_WRITE)) return 4;
    for (i = 0; i < 1024; i++)
        if (pages[i * 1024] != pages) return 5;

    printf("%p %p\n", base, pages);
    fflush(stdout);
    if ((cmd = getchar()) == EOF) return 0;
    if (cmd == 'w')
    {
        if (!VirtualProtect((void *)pages, 4096, PAGE_READWRITE, &old) ||
            old != PAGE_READONLY) return 6;
        pages[0] = NULL;
        if (pages[0]) return 7;
    }
    else if (pages[0] != pages) return 8;
    puts("ok");
    fflush(stdout);
    getchar();
    return 0;
}
"""


def read_reply(proc):
    if not select.select([proc.stdout], [], [], 30)[0]:
        proc.kill()
        raise SystemExit("loader timed out")
    line = proc.stdout.readline()
    if not line:
        raise SystemExit(f"loader failed with exit code {proc.wait()}")
    return line.strip()


def load(stack, folder, *options):
    path = "Z:" + str(folder / "reloc.dll").replace("/", "\\")
    cmd = [args.wine, str(folder / "reloc.exe"), path, *options]
    proc = stack.enter_context(subprocess.Popen(cmd, env=env, stdin=subprocess.PIPE,
                                                stdout=subprocess.PIPE))
    base, pages = (int(value, 16) for value in read_reply(proc).split())
    return proc, base, pages


def check_sharing(folder, pages):
    # A WoW64 loader can launch the probe via start.exe. Identify both
    # processes by the unique path of the DLL mapped alongside the memfd.
    views = []
    for path in Path("/proc").glob("[0-9]*/smaps"):
        try:
            if (path.parent / "comm").read_text().strip() != "reloc.exe":
                continue
            maps = path.read_text()
        except OSError:
            continue
        if str(folder / "reloc.dll") not in maps:
            continue
        for region in re.split(r"(?m)^(?=[0-9a-f]+-)", maps):
            if not region.startswith(f"{pages:x}-"):
                continue
            header, stats = region.split("\n", 1)
            _, perms, offset, dev, inode, *_ = header.split()
            if "memfd:wine-image" not in header or not perms.endswith("p"):
                raise SystemExit(f"expected a private memfd mapping, got {header}")
            # A matching inode alone misses the old per-process relocation
            # writes, which turned every page into anonymous memory.
            shared = sum(map(int, re.findall(r"(?m)^Shared_(?:Clean|Dirty):\s+(\d+)", stats)))
            views.append((dev, inode, offset, shared))
    if len(views) != 2 or views[0] != views[1] or views[0][3] < 4096:
        raise SystemExit(f"expected two views sharing 4096 KiB, "
                         f"got (dev, inode, offset, shared KiB) {views}")


subprocess.run([args.wine, "cmd", "/c", "exit 0"], env=env, check=True, timeout=120)
with tempfile.TemporaryDirectory() as tmp, ExitStack() as stack:
    folder = Path(tmp)
    cc = [args.cc, "-x", "c", "-", "-o"]
    subprocess.run([*cc, folder / "reloc.dll", "-shared", "-nostdlib",
                    "-Wl,--entry,0,--dynamicbase,--image-base,0x50000000,--file-alignment,512"],
                   input=dll.encode(), check=True)
    subprocess.run([*cc, folder / "reloc.exe"], input=loader.encode(), check=True)

    # The first process may use anonymous huge pages. Keep its view alive
    # until the next process has acquired the same server-assigned base.
    with ExitStack() as initial:
        _, initial_base, _ = load(initial, folder)
        writer, base, pages = load(stack, folder)
    reader, other_base, other_pages = load(stack, folder)
    if initial_base != base or base != other_base or pages != other_pages:
        raise SystemExit("loaders did not reuse the dynamic base")
    with ExitStack() as conflict:
        _, alternate, _ = load(conflict, folder, f"{base:x}")
        if alternate == base:
            raise SystemExit("loader ignored the reserved address")
    check_sharing(folder, pages)
    for proc, cmd in ((writer, b"w"), (reader, b"r")):
        proc.stdin.write(cmd)
        proc.stdin.flush()
        if read_reply(proc) != b"ok":
            raise SystemExit("copy-on-write check failed")
print(f"DLL at {base:#x} shared 4 MiB, private write and relocation to {alternate:#x} passed")
