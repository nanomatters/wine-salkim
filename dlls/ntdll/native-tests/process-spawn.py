#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Verify that launching a PE child on Linux doesn't fork the caller's address space."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("wine", help="path to the Wine loader to test")
parser.add_argument("prefix", type=Path, help="dedicated test prefix")
args = parser.parse_args()
env = dict(os.environ, WINEPREFIX=str(args.prefix.resolve()), WINEDEBUG="-all")
cmd = [args.wine, "cmd.exe", "/d", "/c"]

# Start the server and initialize the prefix outside the trace. Trace only the
# calling thread. The short-lived launcher may fork after it has exec'd.
subprocess.run(cmd + ["exit 0"], env=env, check=True, timeout=120)
with tempfile.TemporaryDirectory() as tmp:
    trace = Path(tmp) / "process.trace"
    result = subprocess.run(["strace", "-o", str(trace), "-e", "trace=%process",
                             *cmd, "cmd.exe /d /c exit 37"], env=env, timeout=30)
    if result.returncode != 37:
        raise SystemExit(f"expected exit code 37 from the child, got {result.returncode}")

    spawns = 0
    for line in trace.read_text().splitlines():
        if not re.match(r"(clone3?|v?fork)\(", line) or not re.search(r"= [1-9]\d*$", line):
            continue
        if "CLONE_THREAD" in line:
            continue
        if not line.startswith("vfork(") and not ("CLONE_VM" in line and "CLONE_VFORK" in line):
            raise SystemExit(f"the calling Wine process copied its address space: {line}")
        spawns += 1
    if not spawns:
        raise SystemExit("no process creation observed on the calling thread")
print("PE child launched and exited without copying the caller's address space")
