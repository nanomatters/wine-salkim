# Wayland driver native tests

Run on Linux with a native C compiler:

```sh
make -C dlls/winewayland.drv/native-tests check
```

`BUILD_DIR=/path/to/build` selects another output directory. For sanitizers:

```sh
make -C dlls/winewayland.drv/native-tests check BUILD_DIR="$HOME/tmp/dmabuf-asan" \
    CFLAGS='-O1 -g -std=gnu11 -Wall -Wextra -Werror -fsanitize=address,undefined'
```

The tests compile the production event-coalescing, receive, update-mode and
consumer-state helpers directly. They use real Unix `SOCK_SEQPACKET` sockets,
`SCM_RIGHTS`, and edge-triggered `epoll`. Only interrupted/fatal receive errors
are injected, to exercise those branches deterministically. No sleeps,
compositor, GPU, Wine installation or full Proton build are needed. No test
binaries are installed.

`make dmabuf-import-check` runs the production buffer importer against a small
Wayland server on a private socket. The server rejects the first import and
accepts the next two on the same connection. It also checks that only v6
receives the requested DRM sampling device. The carrier test alternates game
presents with hosted overlay updates and checks the backing buffer requested
for each. The producer test checks that a window thread cannot restack during
detach and that a change in clipping or direct presentation during the channel
query cancels the switch. This target requires the Wayland scanner and the
client and server development libraries.

`make managed-shm-check` creates real Vulkan 1.0 and 1.1 instances and devices
from Wine's translated extension lists. It exercises the 1.0 KHR queries, the
1.1 core queries and device creation when external memory is unavailable.
It also exports a linear dma-buf where the driver supports it.

With two GPUs the test uploads each published shared-memory frame to the other
GPU and checks the bytes in both directions. Both the GPU-written and CPU-copy
paths use alternating queue families when available. The cases cover four pixel
formats, slot reuse, a disabled extension, a rejected import, an imported buffer
mapped at a different address, RGBA channel conversion and device loss. The
receiver also checks the retained frames after the producer destroys its swapchain.

Point `WINE_OBJDIR` at a configured Wine build. Set `WINE_SRCDIR` if its
generated Vulkan and shader headers are in a separate source tree. To require
the GPU-written path on a particular device, pass a substring of its name.

```sh
make -C dlls/winewayland.drv/native-tests managed-shm-check \
    WINE_OBJDIR=/path/to/wine-build WINE_SRCDIR=/path/to/configured-source \
    SHM_TEST_ARGS='--require-import NVIDIA'
```

Coverage includes descriptor ownership on malformed/truncated messages,
drain-to-EAGAIN, late watch registration, subsequent readiness, stale surface
identities, deferred-fence readiness, and legacy versus readiness-driven
consumer states. Teardown tests retain server-like socket duplicates and fill
the reply queue, checking hangup/EOF both before the frame queue fills and
under send backpressure. Successful suspension leaves the socket reusable;
replacement sockets have a distinct identity even while old handles survive.
Update-mode tests cover initial mapping, retained child
presentation, direct-parent buffer restrictions and resuming normal updates.
A socket test exercises delivery and replies while reconfiguration is pending;
it does not simulate a compositor or assert that a frame was displayed. These
are transport/policy unit tests, not an end-to-end Wayland window-lifecycle or
game performance test.

## Input, clipboard and shaped windows

With a configured Wine build and generated Wayland headers, run

```sh
make -C dlls/winewayland.drv/native-tests callback-check shape-check dmabuf-geometry-check \
    WINE_OBJDIR=/path/to/wine-build WINE_SRCDIR=/path/to/wine-source
```

The callback probes drive pointer frames, animated cursors, relative motion, touch
contacts, seat removal and clipboard MIME selection through the driver code.
The keymap probe uses libxkbcommon and a German layout to check dead key
names and accent composition with the C.UTF-8 compose table.
The shape probe compares every mask byte and clipped edges with a pixel loop.
The DMA-BUF geometry probe checks slice coverage and reuse for every nonempty
3×3 mask and verifies hosted client and GDI clipping on a scaled surface.
For GCC AddressSanitizer, add `--param=asan-globals=0` to `CFLAGS` to keep
unused listener tables from pulling unrelated Wine entry points into the probes.

## Child surface stacking

Run this separate WGL probe from this directory on an unobstructed Wayland
desktop with the Wine build under test. Mutter withholds frame callbacks for
covered windows. Compositors that keep sending them can mask this regression.

```sh
x86_64-w64-mingw32-gcc -O2 -x c child-stacking.c.test -x none \
    -o /tmp/child-stacking.exe -lopengl32 -lgdi32 -luser32
env -u DISPLAY WINE_GRAPHICS_DRIVER=wayland WINE_USE_EGL=1 wine /tmp/child-stacking.exe
```

The probe resizes an outer renderer with `SWP_NOZORDER` in both attachment
orders. It then raises and lowers a container with no renderer of its own
and reparents it into the covering window. The green view should appear
above the red cover after the raise and again after reparenting. Expect
zero swaps taking 900 ms or longer in each case.

## Hosted GDI and Direct3D presentation

Run on an unobstructed Wayland desktop with DXVK, presentation feedback
and a libwayland that prints queue names in the client trace.
The blue owner starts a second process. Its popup should turn green, then
cyan, with a white GDI control. It should return to white before it closes.
Run once with GDI painting a layered popup first and once with DXGI
presenting before an ordinary popup is shown. DXGI can report success even
when no frames reach the owner, so check both channels and verify that
presentation continues past the import cache timeout. The owner speeds up
after a second. Between successive feedback requests for the popup, only
the frame requesting feedback should commit its surface. Extra commits
can discard that feedback before the compositor displays the frame.

```sh
x86_64-w64-mingw32-gcc -O2 -x c hosted-presentation.c.test -x none \
    -o /tmp/hosted-presentation.exe -ld3d11 -ldxguid -lgdi32 -luser32
for option in "" GPU_FIRST=1; do
    log="/tmp/hosted-presentation-${option:-gdi}.log"
    env -u DISPLAY -u GPU_FIRST $option WINE_GRAPHICS_DRIVER=wayland \
        WAYLAND_DEBUG=client WINEDEBUG=-all,+timestamp,+waylanddrv,+dmabuf DXVK_LOG_PATH=none \
        wine /tmp/hosted-presentation.exe 2>"$log" || exit 1
    awk -F: '
        /claimed gdi overlay socket/ { gdi = 1 }
        /claimed dmabuf socket/ { gpu = 1 }
        /\{hosted-presentation\.exe\}.*wp_presentation[#@][0-9]+\.feedback\(/ {
            if (popup && commits != 1) bad++
            match($0, /wl_surface[#@][0-9]+/)
            popup = substr($0, RSTART, RLENGTH)
            commits = 0
            requests++
        }
        /\{hosted-presentation\.exe\}/ && popup && index($0, popup ".commit(") { commits++ }
        /^[0-9]+\.[0-9]+:.*feedback-return .*discarded=0 error=0/ { if (!first) first = $1; last = $1 }
        /Got VK_ERROR_OUT_OF_DATE_KHR/ { rejected++ }
        END { exit !(gdi && gpu && last - first > 1.5 && !rejected && requests > 1 && !bad) }
    ' "$log" || exit 1
done
```

## Renderer restart on a persistent child window

Run with DXVK on Wayland. The red renderer exits without releasing its
swapchain. The next process presents green to the same child window.
Both start with generation one, so the owner needs distinct producer IDs
to tell their buffers apart. Check that it imports the first frame twice.

```sh
x86_64-w64-mingw32-gcc -O2 -x c producer-restart.c.test -x none \
    -o /tmp/producer-restart.exe -ld3d11 -ldxguid -lgdi32 -luser32
log=$(mktemp)
env -u DISPLAY WINE_GRAPHICS_DRIVER=wayland DXVK_LOG_PATH=none \
    WINEDEBUG=-all,+timestamp,+waylanddrv,+dmabuf \
    wine /tmp/producer-restart.exe 2>"$log" || exit 1
awk '
    /managed_present send .* frame=1 / {
        for (i = 1; i <= NF; i++)
            if ($i ~ /^producer=/) ids[$i] = 1
    }
    /cache-miss import slot=.* frame_seq=1$/ { imports++ }
    END {
        for (id in ids) count++
        exit !(count == 2 && !ids["producer=0"] && imports == 2)
    }
' "$log" || exit 1
```

## Exclusive producer lifetime

The WGL bridge grants one process exclusive access to each window.
This probe opens three channels, destroys one window, and lets the
renderer exit with the others still open. The parent must be able to
open both surviving channels only after the renderer exits. The test
calls the channel functions directly and needs no OpenGL context.

```sh
x86_64-w64-mingw32-gcc -O2 -x c exclusive-producer.c.test -x none \
    -o /tmp/exclusive-producer.exe -luser32
wine /tmp/exclusive-producer.exe
```

## Shared, overlay and pending producer lifetime

The renderer leaves two references of each kind open on exit. The window
owner must be able to acquire the channel again unless it still holds its
own reference. The probe also checks that a renderer cannot consume
another process's pending swapchain or release its channel.

Run from this directory with `obj` pointing to the 64-bit Wine build.
The internal requests need the matching Wine headers and import library.

```sh
x86_64-w64-mingw32-gcc -O2 -D__WINESRC__ -I"$obj/include" -I../../../include \
    -x c producer-lifetime.c.test -x none -o /tmp/producer-lifetime.exe \
    "$obj/dlls/ntdll/x86_64-windows/libntdll.a" -luser32
wine /tmp/producer-lifetime.exe
```

## Owned popup placement and teardown

Run on an unobstructed Wayland desktop at 100% scale. The probe checks focus
and ownership as a window moves away from its one-pixel helper and back.
The helper has a popup of its own during both transitions. Moving the helper
itself then exercises corner contact, a negative offset and overlap.

```sh
x86_64-w64-mingw32-gcc -O2 -x c popup-placement.c.test -x none \
    -o /tmp/popup-placement.exe -luser32
env -u DISPLAY WINE_GRAPHICS_DRIVER=wayland WAYLAND_DEBUG=client \
    wine /tmp/popup-placement.exe 2>/tmp/popup-placement.log &&
awk '
    match($0, /xdg_popup[#@][0-9]+/) {
        id = substr($0, RSTART, RLENGTH)
        if (/\.get_popup\(/) opened[++popups] = id
        if (/\.destroy\(/) closed[++count] = id
    }
    /Destroying popup owner/ { rebuilt = (popups == 10 && count == 6) }
    /xdg_toplevel[#@][0-9]+\.destroy\(/ && popups >= 5 && count != popups { early++ }
    /\.popup_done\(/ { dismissed++ }
    /\.set_position\(401, 60\)/ { gap++ }
    /\.set_position\(500, 60\)/ { moved++ }
    /\.set_position\(400, 300\)/ { corner++ }
    /\.set_position\(-2, 60\)/ { left++ }
    END { exit !(rebuilt && popups == 10 && count == 10 && !early && !dismissed &&
                 gap && moved && corner && left && closed[3] == opened[3] &&
                 closed[4] == opened[7] && closed[5] == opened[6] && closed[6] == opened[5] &&
                 closed[7] == opened[10] && closed[8] == opened[9] && closed[9] == opened[8] &&
                 closed[10] == opened[4]) }
' /tmp/popup-placement.log
```

The first three xdg popups correspond to the initial shared edge, the
restored edge and the final overlap. Closing the third must leave its sibling
and that sibling's popup intact. Reparenting popups 5–7 must release them
innermost first and recreate all three as popups 8–10 before the owner closes.
Closing the owner must then release the rebuilt branch before popup 4.

## Presentation feedback

`make presentation-check BUILD_DIR=/path/to/build` compiles the production
presentation registry branch and both ordinary and HWND dmabuf feedback
callbacks. It checks version negotiation, fixed and variable cadence, legacy
feedback, successive cadence changes, unknown bits and discarded feedback.
Multipart feedback retains the latest timestamp and existing flag aggregation
but leaves cadence unspecified. Real Unix packet sockets verify the dmabuf
release record and its unchanged layout. Wayland proxy and client callbacks are
injected; this does not test compositor timing or game frame pacing.

`make timing-check BUILD_DIR=/path/to/build` also runs as part of
`presentation-check`. It compiles the production managed feedback handler and
Vulkan timing query. It checks fixed, variable and unknown cadence, including
VRR with tearing, cadence changes at an unchanged refresh period, stale and
discarded feedback, startup values, error outputs and host forwarding. Release
draining and platform calls are injected, so this checks metadata and locking
scope rather than Vulkan presentation timing support or actual display timing.

## Keyboard defaults

`make keyboard-check BUILD_DIR=/path/to/build` checks the focused host-layout
publication change. The native fixture compiles production win32u queries,
activation, name lookup and translation functions, server handlers, input-context
operations and Wayland publication. Server transport, registry metadata and small
German/US keyboard tables are injected.

The principal case is an English locale with a German keyboard on a windowless
worker. It checks `MapVirtualKeyEx`, `GetKeyNameText` and `ToUnicodeEx`, explicit
thread selections, process isolation, startup name-cache invalidation, publication
failure and retry, repeated group events, and initialization cleanup. Queries must
not change selection or notification state. Intervening queries must not suppress
`WM_INPUTLANGCHANGE`. Current-thread queries must not contact the server.
Creating or attaching an IME context must not activate a thread layout.
Lazy activation must not pin a missing locale placeholder when driver loading
publishes the actual host layout. Configured selections and drivers without
table-based layouts retain their existing behavior. Keyboard capability loss
must clear the old group and default before a new keyboard supplies its state.

The IME fixture verifies that a host-default update does not make deactivation
select the new IME before deselecting the existing UI. It also checks that the
existing `ImmActivateLayout` behavior is preserved.

The [runtime probe](keyboard-default-runtime.md) runs the real rebuilt client and
server in a disposable prefix. Neither fixture replaces actual compositor/game
testing. Layout loading, enumeration and loaded-layout lifetime are outside this
change.

## Monitor placement and fullscreen targets

`make output-hdr-check WINE_OBJDIR=/path/to/configured/wine WINE_SRCDIR=/path/to/wine`
tests monitor publication against simulated connector properties, including dimmed SDR,
HDR with and without headroom, unavailable connector state and explicit overrides.
It also delivers Wayland colour changes before simulated KMS commits and checks
that a delayed connector read corrects the published state in both directions.
It requires a configured Linux build with libdrm HDR metadata support and generated
Wayland protocol headers.

`make monitor-check BUILD_DIR=/path/to/build` runs seven suites that compile
the production C functions with injected platform calls:

- `display-cache.py` tests win32u's accepted physical layout query and publication
  locking. Its cached sources use Video registry aliases such as `0000`, whose
  opened keys resolve to connector names. It covers failed identity queries,
  bootstrap, snapshot capacity and physical versus emulated modes.
- `display-publication.py` tests win32u's publication and cache-refresh control
  flow. A pending replacement must skip committing devices, release the
  publication lock and GPU probe data, and reload the previous accepted display
  snapshot. Startup without a snapshot still fails rather than inventing a
  monitor. A later completed update publishes normally.
- `display-notification.py` tests Wayland's opt-in asynchronous application
  notification after publication. It compares attached connector identities,
  placement, primary selection and current/physical modes rather than union
  bounds. Identical events and enumeration-only changes do not notify again.
  Removal, restoration, in-place rearrangement, mode changes, invalid identities,
  allocation failures and source reference cleanup are covered. Existing
  non-Wayland host and application-initiated mode change paths are unchanged.
  Message transport and registry publication are injected calls, so this does
  not replace a Wine window message integration test.
- `monitor-layout.py` tests incremental startup announcements in both monitor
  orders, delayed geometry, hotplug and mixed scaling. Startup coordinates
  remain provisional until a complete desktop layout has been accepted.
- `output-layout.py` tests primary selection and accepted layout reconciliation.
  It covers missing and partial snapshots, monitor removal and re-enabling a
  monitor while the previous coordinate map remains authoritative. Delayed
  replacement modes defer publication before any device callback. Repeated
  pending updates, startup, recovery, removal of a pending output and a ready
  survivor with an unrelated pending output are covered.
- `fullscreen-outputs.py` tests retained output identity, explicit versus
  window-following targets, removal, presentation invalidation and reference
  cleanup.
- `monitor-outputs.py` tests enter/leave delivery, owner-thread reconciliation,
  ambiguous memberships, virtual desktops, window positioning and separation
  of fullscreen intent from compositor placement. It also runs the configure,
  accepted geometry and acknowledgement chain in both configure/enter orders.
  Repeated hotplug checks disable the initial output, restore it with a new
  identity and remove the other output while presentation remains on the
  survivor. They verify origin rebasing without a fresh enter event, unchanged
  state updates preserving Win32u and inferred fullscreen, and real geometry,
  style, hide or minimize changes leaving the preservation path.
  The output-removal regression also runs the production toplevel visibility
  decision while the old HWND is outside the surviving desktop. The replacement
  fullscreen configure must be acknowledged before the survivor's enter arrives.
  Explicit hiding, cloaking, minimize capabilities and fullscreen exit retain
  their existing visibility behavior. The visibility test injects platform calls
  and does not run native presentation or compositor frame callbacks.
  Fullscreen preservation tests also exercise the production driver decision
  before mode inference. They retain win32u's newly detected fullscreen state,
  reject hide, minimize and style transitions, and consume the internal geometry
  waiver before subsequent application position changes.
  Application retargeting tests request A, accept compositor placement on B,
  then request A again through the production window-position decisions.
  They verify one renewed request, preservation through pending configures and
  stale membership reconciliation, and no repeated requests from passive
  updates. Size-only changes retain the chosen monitor, including Vulkan WINDOW
  targets. Settled application moves on the requested and observed output do
  not renew fullscreen. Unknown or ambiguous membership, pending configures,
  unconfirmed fullscreen and an already deferred request retain renewal.
  Moving to another output still sends one request. Virtual desktops, fixed
  Vulkan targets and fullscreen style guards
  retain their separate selection rules. These tests extract the target and
  preservation blocks and supply mode-query results and Win32 calls with mocks.

`WAYLANDDRV_PRIMARY_MONITOR` selects the primary when a Wine session first
publishes its desktop. Processes joining that session reuse its shared Windows
coordinate map rather than applying a conflicting local origin. A compositor
move updates the window's observed monitor without turning the observation into
a new fullscreen request. Wayland has no global window-position event, so
windowed placement remains synthetic and enter/leave does not move or clamp
windowed dialogs. Only settled fullscreen membership adjusts the Win32 origin.
An explicit Vulkan monitor stays fixed. Configures change the accepted size
before owner-thread output reconciliation changes the fullscreen origin.
An application fullscreen move renews its monitor request even if the same
monitor was requested before the compositor relocated the window. Its output
identity survives configure processing. Passive reconciliation and resizing
alone do not renew that request.
Each new window synchronizes its process's layout before its initial Win32
rectangle is interpreted. This query runs without the driver window lock.
Connector names are resolved once when win32u loads each source, including
registry aliases. Repeated layout reads use those cached names.
Wayland explicitly requests asynchronous `WM_DISPLAYCHANGE` application
notifications after an accepted attached topology or display mode changes.
Repeated identical output events still refresh the desktop but do not emit
another application broadcast. Other drivers retain their existing host-change
notification policy.
When the last initialized output disappears but a replacement has already been
announced, Wine retains the published Win32 display snapshot until the output's
initial mode arrives. The existing output events retry publication without a
timer or blocking wait. Removed Wayland outputs are still released immediately.
Ready surviving outputs and genuinely empty output lists keep their existing
publication policy.

`source-name.py` additionally tests the production connector-name helper through
real registry links in a dedicated Wine prefix below its build directory:

```sh
python3 dlls/winewayland.drv/native-tests/source-name.py \
    --build-dir "$HOME/tmp/wayland-monitor-tests/registry-link" \
    --wine /path/to/wine
```

It requires a MinGW compiler and leaves its own test keys in that isolated
prefix. It neither launches a game nor tests compositor window placement.

The default compiler target is native. For the 32-bit and 64-bit reconciliation
matrix, including sanitizers:

```sh
python3 dlls/winewayland.drv/native-tests/monitor-outputs.py \
    --bits all --sanitizers --build-dir "$HOME/tmp/wayland-monitor-tests/monitor"
```

The other suites accept `--cc` and `--cflags` for a 32-bit or sanitized run.
`check-driver-build.py` additionally compiles the live changed translation
units with an existing Wine build's configuration, rather than its staged
source copies. Add `--all` to compile all driver translation units and check
consumers of the changed shared structures. `--win32u` includes the display
cache translation unit:

```sh
python3 dlls/winewayland.drv/native-tests/check-driver-build.py \
    --all --win32u \
    --wine-build /opt/devel/wineland/build \
    --output-dir "$HOME/tmp/wayland-monitor-tests/driver"
```

Use repeated `--source` arguments to compile selected repository-relative C
sources instead of the default driver files. This option cannot be combined
with `--all` or `--win32u`:

```sh
python3 dlls/winewayland.drv/native-tests/check-driver-build.py \
    --source dlls/win32u/input.c \
    --source dlls/winewayland.drv/wayland_keyboard.c \
    --wine-build /opt/devel/wineland/build \
    --output-dir "$HOME/tmp/wayland-keyboard-tests/compile"
```

These are implementation-level regression tests. They do not prove actual
compositor placement or game behaviour. Runtime checks should cover moving a
window between unequal-resolution and mixed-scale outputs, fullscreen and
virtual-desktop presentation, monitor rearrangement and unplugging a targeted
output. Check `+waylanddrv` traces for the requested and observed output and
compare the game's reported monitor after the owning thread applies placement.

## Event reader lifetime

`make reader-check BUILD_DIR=/path/to/build` tests startup failure, publication
ordering, fatal display errors and clipboard callback handoff. The runner
compiles the production functions with injected platform calls. A real pthread
starts before publication and must wait for both the driver and its desktop.
Clipboard tests cover FIFO delivery, invalid and replayed messages, the wrong
receiving thread, allocation and posting failures, window destruction and
undelivered work after owner-thread termination. These tests do not create Wine
threads or simulate PE callbacks.

The signal tests also cover the ntdll prerequisite. Unix-only readers must not
install PE TLS when a signal arrives in a WoW64 process. Ordinary PE threads
must retain their TLS and syscall-dispatch transitions. These tests inject the
TLS operation rather than changing the test runner's real FS base.

`reader-lifetime.c.test` is a separate PE integration probe. Build it with MinGW
and run it only in a disposable Wine prefix on an isolated compositor. Its TLS
callback loads the display driver and terminates application-visible threads
whose start address is in the PE Wayland driver. The old reader is found and
terminated. A Unix system reader is not in the thread snapshot. The probe also
checks that ordinary application threads remain terminable and exercises
window creation, painting, maximizing and restoring. Use `+waylanddrv` traces
to check configure dispatch. Painting alone does not prove host visibility.

`reader-callbacks.c.test` and `reader-hook.c.test` check the callback handoffs in a real
Wine runtime. Build the latter as a DLL exporting undecorated names. Pass its
path and the value of `WM_WAYLAND_NOTIFY_REORDER` to the probe. It posts the
driver message and verifies that an in-context WinEvent hook runs on its UI
thread. This does not simulate real pointer exposure or stacking.

The probe then offers `CF_TEXT`. In the isolated Wayland session, request
`text/plain;charset=utf-8` with `wl-paste` and check for
`reader-clipboard-source`. This exercises Unicode synthesis on clipboard
export. Copy `reader-clipboard-replacement` with `wl-copy` to verify selection
delivery and clipboard import. Run the probes as 64-bit, native 32-bit and
WoW64 processes. Keep generated binaries and logs under a persistent build
directory such as `$HOME/tmp/wayland-reader-tests`.

The `.c.test` suffix keeps these standalone programs out of the driver's
automatically generated source list. Compile them with an explicit `-x c`.
For example, from this directory:

```sh
reader_build="$HOME/tmp/wayland-reader-tests"
mkdir -p "$reader_build"
x86_64-w64-mingw32-gcc -O2 -g -x c reader-lifetime.c.test -x none \
    -o "$reader_build/reader-lifetime.exe" -luser32 -lgdi32
x86_64-w64-mingw32-gcc -O2 -g -shared -Wl,--kill-at -x c reader-hook.c.test -x none \
    -o "$reader_build/reader-hook.dll"
x86_64-w64-mingw32-gcc -O2 -g -x c reader-callbacks.c.test -x none \
    -o "$reader_build/reader-callbacks.exe" -luser32
```

Use `i686-w64-mingw32-gcc` to build 32-bit probes for native 32-bit and WoW64 runs.

## System-thread exceptions

`reader-exceptions.c.test` tests real faults on a thread created with
`PsCreateSystemThread`. Build it both as a Unix library and as a PE executable.
It requires a matching Wine build and a private runtime containing the ntdll
changes. Use a disposable prefix. No compositor or GPU is required.

For a 64-bit build, set `reader_source` to the Wine source tree,
`reader_wine_build` to its configured build directory, and `reader_runtime` to
the private runtime. Keep test outputs in a persistent directory:

```sh
reader_build="$HOME/tmp/wayland-reader-exceptions"
mkdir -p "$reader_build"
cc -shared -fPIC -O2 -g -D__WINESRC__ -DWINE_UNIX_LIB \
    -I"$reader_wine_build/include" -I"$reader_source/include" \
    -x c reader-exceptions.c.test -x none \
    "$reader_runtime/lib/wine/x86_64-unix/ntdll.so" -Wl,-z,defs \
    -o "$reader_runtime/lib/wine/x86_64-unix/reader-exceptions.so"
x86_64-w64-mingw32-gcc -O2 -g -x c reader-exceptions.c.test -x none \
    -o "$reader_build/reader-exceptions.exe"
WINEPREFIX="$reader_build/prefix" "$reader_runtime/bin/wine" \
    "$reader_build/reader-exceptions.exe" guarded
WINEPREFIX="$reader_build/prefix" WINEDEBUG=-all,+seh "$reader_runtime/bin/wine" \
    "$reader_build/reader-exceptions.exe" fatal
```

The guarded run must exit with status 0. It checks invalid source and destination
buffers in `NtReadVirtualMemory`, direct Unix `__TRY` recovery, successful work
after a recovered fault, and delivery of a suspend signal. The fatal run must
exit with status 5, the Unix exit status for `STATUS_ACCESS_VIOLATION`, and log
`Exception c0000005 in system thread`. Neither run may invoke the probe's PE
vectored exception handler.

For native 32-bit Wine, build the Unix helper with `cc -m32`, the matching
32-bit build headers and ntdll, and use the `i386-unix` runtime directory.
Build the PE launcher with `i686-w64-mingw32-gcc`. For WoW64, use that 32-bit
launcher with the 64-bit Unix helper and a separate `WINEARCH=wow64` prefix.

## File drops from the desktop

Build the target with either MinGW compiler in a test prefix where Z: maps
to the Unix root. Create two files and select both in a native file manager.

```sh
x86_64-w64-mingw32-gcc -O2 -Wall -x c drag-files.c.test -o drag-files.exe -lole32 -luuid -lshell32
touch '/tmp/test Ω#%.txt' /tmp/two.txt
wine drag-files.exe legacy
```

Drop the files in the centre of the window in that order within five
seconds. Repeat with `ole` for an OLE target, `reject` for a target returning
`DROPEFFECT_NONE`, and `cancel` to move out again before releasing. Each
run checks the file list and the number of enter, leave and drop calls.

## File drags to the desktop

Use the same files and prefix as above. The native GTK 3 peer can both
send the two URIs and verify their exact contents on receipt. Place the
windows side by side so neither can obscure the other when focused.

```sh
cc -O2 -Wall -x c drag-peer.c.test -o drag-peer $(pkg-config --cflags --libs gtk+-3.0)
x86_64-w64-mingw32-gcc -O2 -Wall -x c drag-source.c.test -o drag-source.exe -lole32 -luuid -lshell32
GDK_BACKEND=wayland ./drag-peer &
wine drag-source.exe
```

Drag from Wine onto the GTK peer with the left button, move within the
peer and release. It should print `files OK`. The source expects copy as
the only effect, a released button and no remaining capture. Repeat with
`cancel` to return to the source before releasing, `abort` to cancel from
the source as soon as the peer accepts, and `local` to release inside Wine
without crossing the edge. For both Windows probes also use the i686
compiler to check the 32-bit path.
