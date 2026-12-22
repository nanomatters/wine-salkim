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

# Multiple fixups on the same page still cost only one private page.
dll = r"""
__declspec(dllexport) const void *const pages[1024][1024] = {[0 ... FIXUP_PAGES - 1] = {pages, pages}};
"""

loader = r"""
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    void *reserve = argc > 3 ? (void *)strtoul(argv[3], NULL, 16) : NULL;
    int fixup_pages = atoi(argv[2]);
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
        ((sec->PointerToRawData & 4095) == 0) != (nt->OptionalHeader.FileAlignment == 4096) ||
        sec->SizeOfRawData < 0x400000 ||
        (sec->Characteristics & IMAGE_SCN_MEM_WRITE)) return 4;
    for (i = 0; i < 1024; i++)
        if (pages[i * 1024] != (i < fixup_pages ? pages : NULL)) return 5;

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


def load(stack, folder, fixup_pages, *options):
    path = "Z:" + str(folder / "reloc.dll").replace("/", "\\")
    cmd = [args.wine, str(folder / "reloc.exe"), path, str(fixup_pages), *options]
    proc = stack.enter_context(subprocess.Popen(cmd, env=env, stdin=subprocess.PIPE,
                                                stdout=subprocess.PIPE))
    base, pages = (int(value, 16) for value in read_reply(proc).split())
    return proc, base, pages


def check_sharing(folder, pages, expect_copy):
    # A WoW64 loader can launch the probe via start.exe. Identify both
    # processes by the unique path of the DLL mapped alongside the memfd.
    backing = "memfd:wine-image" if expect_copy else str(folder / "reloc.dll")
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
        for region in re.split(r"(?m)^(?=[0-9a-f]+-)", maps)[1:]:
            # An aligned section can share a mapping with the PE header.
            header, stats = region.split("\n", 1)
            addresses, perms, offset, dev, inode, *_ = header.split()
            start, end = (int(x, 16) for x in addresses.split("-"))
            if not start <= pages < end:
                continue
            if backing not in header or not perms.endswith("p"):
                raise SystemExit(f"expected a private mapping of {backing}, got {header}")
            # A matching inode alone misses the old per-process relocation
            # writes, which turned every page into anonymous memory.
            shared = sum(map(int, re.findall(r"(?m)^Shared_(?:Clean|Dirty):\s+(\d+)", stats)))
            views.append((dev, inode, int(offset, 16) + pages - start, shared))
    if len(views) != 2 or views[0][:3] != views[1][:3] or (expect_copy and min(v[3] for v in views) < 4096):
        raise SystemExit(f"unexpected views of {backing}, "
                         f"got (dev, inode, offset, shared KiB) {views}")


def run_case(stack, alignment, fixup_pages, expect_copy):
    folder = Path(stack.enter_context(tempfile.TemporaryDirectory()))
    cc = [args.cc, "-x", "c", "-", "-o"]
    subprocess.run([*cc, folder / "reloc.dll", "-shared", "-nostdlib",
                    f"-DFIXUP_PAGES={fixup_pages}",
                    f"-Wl,--entry,0,--dynamicbase,--image-base,0x50000000,--file-alignment,{alignment}"],
                   input=dll.encode(), check=True)
    subprocess.run([*cc, folder / "reloc.exe"], input=loader.encode(), check=True)

    # The first process may use anonymous huge pages. Keep its view alive
    # until the next process has acquired the same server-assigned base.
    with ExitStack() as initial:
        _, initial_base, _ = load(initial, folder, fixup_pages)
        writer, base, pages = load(stack, folder, fixup_pages)
    reader, other_base, other_pages = load(stack, folder, fixup_pages)
    if initial_base != base or base != other_base or pages != other_pages:
        raise SystemExit("loaders did not reuse the dynamic base")
    with ExitStack() as conflict:
        _, alternate, _ = load(conflict, folder, fixup_pages, f"{base:x}")
        if alternate == base:
            raise SystemExit("loader ignored the reserved address")
    check_sharing(folder, pages, expect_copy)
    for proc, cmd in ((writer, b"w"), (reader, b"r")):
        proc.stdin.write(cmd)
        proc.stdin.flush()
        if read_reply(proc) != b"ok":
            raise SystemExit("copy-on-write check failed")
    print(f"alignment {alignment}, {fixup_pages} relocated pages, "
          f"{'shared copy' if expect_copy else 'file mapping'}, "
          f"private write and relocation from {base:#x} to {alternate:#x} passed")


subprocess.run([args.wine, "cmd", "/c", "exit 0"], env=env, check=True, timeout=120)
for case in ((512, 1024, True), (512, 1, True), (4096, 1, False), (4096, 512, False), (4096, 513, True)):
    with ExitStack() as stack:
        run_case(stack, *case)
