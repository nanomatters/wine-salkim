"""Run the Wine import code against a Wayland server over a private socket."""
import argparse
from pathlib import Path
import shlex
import subprocess


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--build-dir", required=True, type=Path)
    parser.add_argument("--cc", default="cc")
    parser.add_argument("--cflags", default="-O2 -g")
    args = parser.parse_args()
    here = Path(__file__).resolve().parent
    out = args.build_dir.resolve()
    out.mkdir(parents=True, exist_ok=True)
    source = (here.parent / "wayland_dmabuf.c").read_text()
    start = source.index("static BOOL wayland_hwnd_dmabuf_desc_is_shm(")
    function = source.index("static struct wl_buffer *wayland_hwnd_dmabuf_reimport_wl_buffer(", start)
    end = source.index("\n}\n", function) + 3
    (out / "import.inc").write_text(source[start:end])
    source = (here.parent / "wayland_surface.c").read_text()
    functions = []
    for signature in ("static void wayland_surface_fill_carrier(",
                      "static void wayland_surface_attach_client_carrier(",
                      "void wayland_surface_commit_dmabuf_children("):
        start = source.index(signature)
        functions.append(source[start:source.index("\n}\n", start) + 3])
    (out / "carrier.inc").write_text("\n".join(functions))
    start = source.index("static BOOL wayland_client_surface_is_unmaskable(")
    end = source.index("static void wayland_client_surface_present(", start)
    (out / "producer.inc").write_text(source[start:end])
    protocol = here.parent / "linux-dmabuf-unstable-v1.xml"
    for mode, filename in [("client-header", "client.h"), ("server-header", "server.h"),
                           ("private-code", "protocol.c")]:
        subprocess.run(["wayland-scanner", mode, protocol, out / filename], check=True)
    flags = subprocess.check_output(["pkg-config", "--cflags", "--libs", "wayland-client",
                                     "wayland-server"], text=True)
    subprocess.run(shlex.split(args.cc) + shlex.split(args.cflags) + [
        "-D_GNU_SOURCE", "-D__WINESRC__", "-UNDEBUG", "-Wno-unused-parameter",
        "-I" + str(here.parents[2] / "include"), "-I" + str(out),
        "-x", "c", str(here / "dmabuf-import.c.test"), str(here / "dmabuf-carrier.c.test"),
        str(here / "dmabuf-producer.c.test"), "-pthread", str(out / "protocol.c"),
        "-o", str(out / "test")] + shlex.split(flags), check=True)
    subprocess.run([out / "test"], check=True, timeout=10)


if __name__ == "__main__":
    main()
