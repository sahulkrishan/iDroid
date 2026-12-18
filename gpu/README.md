# Hardware rendering

The GPU host needs Android 11 or later: on Android 10 there is CPU rendering alone, where chosen.
On Android 11 the display link assigns each live buffer an ID until the reader removes it.
On Android 12 and later it uses the platform buffer IDs.

iOS draws with Metal. Here Metal's commands are carried out by the Android device's GPU
through Vulkan, with [reims-vgpu](https://github.com/steelbrain/reims-vgpu) (a
paravirtual Metal device made for macOS guests) doing both ends of it:

```
iOS process                          ikernel                    gpu-host (Android process)
  Metal                                the accelerator's          the device: libreims_vgpu.so
  reims-graphics.bundle  -- IOKit -->  user clients       --->    Metal's commands on Vulkan
  (the Metal driver)                   kernel/gpu.cpp     socket  (metal2vulkan), the display
```

- **The bundle** (`reims-graphics.bundle`) is reims-vgpu's guest Metal driver, built for
  iOS out of its tree and put into the root at `/System/Library/Extensions`. iOS's Metal
  loads it for the accelerator service ikernel's registry shows (`RgfxAccelerator`).
- **ikernel** carries the bundle's calls as they are (`kernel/gpu.cpp`, `gpu_link.h`) to
  the host over a socket (`--gpu SOCKET`), and maps the memory the host grants.
- **gpu-host** (`gpu/host`) holds the library's graphics device and does what the guest's
  kernel extension does on a Mac: the control ring, the region's blocks, contexts, shared
  events. It also shows the frames: each swap's surface is drawn into an AHardwareBuffer
  that goes to the app's layer (`kernel/display_link.h`), no copy on the way.

The app carries all of it and uses it by itself (below); `scripts/boot-gpu.sh` is the
same thing as adb's shell user, for development.

## What is where

| Path | What |
| --- | --- |
| `gpu/patches/` | this tree's changes to the upstream sources, each against one commit, a series of patches for each, one change a patch: `reims-vgpu/` (the library's Android port, its Android window, the bundle's iOS changes), `metal2vulkan/` (driver workarounds, the floor's optional features, the XR10 blends), and `mesa/` (Android gralloc modifier import for Turnip). `reims-vgpu/prepare.sh` runs `android-as-linux.py`, the mechanical first step of the port, on the pinned commit before the series: the patches hold only what was written by hand ([The patches](#the-patches)) |
| `gpu/sources.lock` | the upstream sources and the commit of each this tree is made against |
| `gpu/host/` | `gpu-host`, `vulkan_shim.c` for `--driver` (Mesa's Turnip or PanVK through libadrenotools, [docs/gpu/adreno-740-turnip.md](../docs/gpu/adreno-740-turnip.md), [docs/gpu/mali-panvk.md](../docs/gpu/mali-panvk.md)) and `vulkan_adapt.c` for `--adapt` (Vulkan 1.1 and 1.2) |
| `gpu/bundle/compat/` | what the iOS SDK lacks for the bundle's build: a few headers, and the link stub of the private IOGPU framework; `watch/`: two constants of Metal that watchOS's does not export, for the watch's bundle (the same objects linked once more and marked as watchOS's, `build/gpu/bundle-watch`, which `build-apk.sh` packs as `assets/gpu-watch`) |
| `gpu/record/` | `record-device.c` writes what a driver reads of a device before it opens a context; `adreno840.igdv` is that record of an Adreno 840 (ikernel `--gpu-record FILE` answers the bundle from it with no host: a device object and nothing drawn) |
| `gpu/tests/` | tests run on the device |
| `gpu/perf/` | frame rate measurement |
| `gpu/env.sh` | paths and the NDK's compilers, sourced by all of these |
| `docs/gpu/` | GPU engineering notes, root-cause investigations, and driver workaround references |
| `scripts/gpu-sources.sh`, `build-gpu.sh`, `boot-gpu.sh`, `test-gpu.sh`, `panel.sh` | below |

The sources themselves are not in this repository: `scripts/gpu-sources.sh` clones them
into `work/src` (ignored) at the commits the patches are against and applies the patches.
Work on them there, in commits; `scripts/gpu-sources.sh save` writes the commits back to
`gpu/patches`, which is what gets committed ([The patches](#the-patches)).

## Requirements

Besides the device and build requirements ([README.md](../README.md),
[docs/building.md](../docs/building.md)):

- a device whose Vulkan driver metal2vulkan's runtime accepts (it checks a floor of
  features as it starts). Tested on Adreno 840 (Qualcomm's driver, Vulkan 1.4.295,
  Android 16), ARM Mali-G715 (Google Pixel 9a / Tensor G4, driver `v1.r54p3`, Vulkan
  1.4.343), and ARM Mali-G2 Ultra NX MC12 (MediaTek MT6995 / Dimensity 9600 Pro, driver
  `v1.r56p0`, Android 17). A watch's system draws with less: where no driver's device is
  over the floor, the app starts its host once more under the small floor
  (`M2V_SMALL_FLOOR`; floor.rs, `small`: `shaderOutputLayer` not required, compute
  workgroups of 512), and the GPU then draws for the apps alone, the window server
  compositing on the CPU (`--gpu-not backboardd`, with fwprep's `idroid-restore-apps`).
  On ARM Mali-G78 (Google Pixel 6 / Tensor, driver `v1.r54p3`, Vulkan 1.4.305),
  apps and wallpaper extensions can use Metal under the small floor while
  `backboardd` composites on the CPU. This driver needs no API translation.
  For a phone without the [adapter](#vulkan-adapter), or if that attempt fails,
  the app can still accelerate just the built-in wallpaper extensions and the
  camera service. To try this services-only mode in a development boot, start the host with
  `M2V_SMALL_FLOOR=1` and pass `--gpu SOCKET --gpu-only MercuryPosterExtension
  --gpu-only CollectionsPoster` to ikernel. When the guest has the Camera2 provider
  (`/System/Library/MediaCapture/ISP.mediacapture`), add `--gpu-only cameracaptured`
  and omit `--gpu-not cameracaptured` from the development script's options. The
  preview graph needs Metal even when Camera.app draws on the CPU. If the service
  cannot use the GPU, ikernel omits the camera for that boot. A `no-gpu` file still
  disables the host. The app starts this host only where CPU rendering was chosen (below). The CPU window server needs standard-gamut snapshots and PNG
  gallery resources. The Android app sets aside previous ATX scratch caches on upgrade.
- [rustup](https://rustup.rs). The reims-vgpu working copy names its toolchain (a dated
  nightly, installed on first use); that toolchain needs the Android target:
  `rustup target add aarch64-linux-android` run inside `work/src/reims-vgpu`.

The build needs no firmware: the private IOGPU framework the bundle links against is
`gpu/bundle/compat/IOGPU.framework/IOGPU.tbd`, a stub naming the one class it takes.

## In the app

`scripts/build-apk.sh` puts what `scripts/build-gpu.sh` built into the package: the host,
its library and the library's compile helper as native libraries (`libgpuhost.so`,
`libreims_vgpu.so`, `libreims_vgpu_compile.so`: programs named as libraries, the one way
an app may run a file, and without their debug information: 11 MB more in the package),
and the Metal bundle among the assets. Opening the app starts the host as a process of
the app, puts the bundle into the root, and boots iOS with the options
`scripts/boot-gpu.sh` gives it (`app/src/.../Gpu.java`). No adb, no other user, nothing
outside the app's sandbox. By default the relay forwards the packets and fences in both
directions. To try a single hop on a normal app boot, put two lines in gpu-host.args:
`--env` and `IDROID_DISPLAY_DIRECT=1`. Look for `the display: direct app link` in the
host log. The host connects only to the app process that launched it, not another
listener with the same UID. While that parent is alive, setup failures retry the direct
connection rather than switching transports. A surviving guest uses the usual relay
after an app restart, as do development boots. The display protocol and Vulkan driver
selection are unchanged.
Remove both lines and restart the GPU host to return to the relay. No app data reset is needed.

Where the package carries bundled Mesa drivers (`scripts/build-gpu.sh driver`: Turnip for the
Adreno 6xx and 7xx and PanVK for ARM Mali's kbase, with libadrenotools' hooks and
`libidroid_vulkan.so`, which `build-apk.sh` packs as native libraries), Settings offers
**GPU Driver**: Auto, a bundled driver, or the system driver. On a first boot or after the
package or system changes, Auto tries the device's own driver first; a usable system driver
keeps drawing, and a bundled driver is the fallback. A chosen bundled driver is tried first.
Turnip is preferred on the SoCs that need it (the Adreno 740's case,
[docs/gpu/adreno-740-turnip.md](../docs/gpu/adreno-740-turnip.md)), and in Auto PanVK is
considered only on Mali's kbase
([docs/gpu/mali-panvk.md](../docs/gpu/mali-panvk.md)). The host is started with `--driver`
on the package's library directory. `files/gpu-driver` keeps which driver the last host took
a device with (and an optional third line, `adapt` or `small`, when the winning attempt used
a reduced mode after a capability refusal), tried first at the next boot while the package
and the system are the same (an update of either tries the device's own driver at the normal
floor first again). The `driver` part builds Turnip from the pinned Mesa and PanVK from the
pinned JimVulkan/mali-panvk tree. It needs Meson, Python's mako, packaging and pyyaml, flex,
bison, glslangValidator and CMake; PanVK additionally needs Linux, Ninja, pkg-config, clang,
LLVM, libclc and the SPIR-V LLVM translator of one major version, and SPIRV-Tools 2024.1 or
newer. `TURNIP=FILE` takes a `libvulkan_freedreno.so` built elsewhere, with
`TURNIP_NOTICES=FILE`, its notices (its Mesa, and the copyright notices and terms of what is
built into it); `PANVK=FILE` takes a `libvulkan_panfrost.so` with `PANVK_NOTICES=FILE`;
`PANVK=none` leaves PanVK out (Turnip and the shim only), for hosts without PanVK's Linux
toolchain ([docs/gpu/mali-panvk.md](../docs/gpu/mali-panvk.md)).

Where the host does not start (no GPU the library takes, a package built without
`build/gpu`), the device is not supported: the setup guide stops at its GPU step, and a
system installed by an earlier version is not booted but opens the guide there. Drawn on the
CPU iOS is slow, and where a device got that without asking, it read as a bug of iDroid's.
The GPU step offers CPU rendering to who asks for it, behind a dialog that says what to
expect and can be confirmed only after a few seconds; Settings turns it off again. With it
the app boots iOS on the CPU as before and keeps the host that serves the wallpapers and the
camera alone. An empty file `no-gpu` beside the guest's root leaves the host out on purpose.
`scripts/boot-gpu.sh --sw` and the `shell` target do not go through the app and are not
affected. Safe mode still draws on the CPU, on a device whose GPU can draw for iOS.
The host's log is `files/gpu-host.log`.

```sh
scripts/gpu-sources.sh && scripts/build-gpu.sh && scripts/build.sh && scripts/build-apk.sh
scripts/demo.sh                 # installs the app and the firmware, and opens it
```

On a Mac with the command line tools and no Xcode, `scripts/build-gpu.sh lib host` has no Metal
compiler to run (`xcrun: unable to find utility "metal"`); `RVG_COMMITTED_METALLIBS=1` in its
environment takes the metallibs committed in the working copy instead, the path a Linux host always
takes, whose record is checked against these sources the same way. It is the opt-in and nothing else:
a Mac whose Xcode has a compiler that runs takes the committed metallibs too when the variable is
set, and the build says so, because those are the ones it then links. The APK workflow builds the
library on a Linux runner, which takes them anyway; only the guest's parts and the Metal bundles
are built on a Mac there.

### Vulkan adapter

To include the adapter without building Mesa, use these GPU build steps before
`scripts/build-apk.sh`. The `driver` target also includes the adapter.

```sh
scripts/gpu-sources.sh reims-vgpu metal2vulkan libadrenotools
scripts/build-gpu.sh lib bundle host shim
```

For a phone or iPad, setup and boot try each driver at the normal floor first (unless
`files/gpu-driver` remembers an earlier `adapt` or `small` winner for the current package
and system build). If none qualifies, the app next tries the system driver with
`M2V_SMALL_FLOOR=1` and no `--adapt`: native Vulkan 1.3+ drivers that only lack
`shaderOutputLayer` or 1024-thread compute workgroups (such as ARM Mali-G57/G68) qualify
for full GPU composition (capped at 60 Hz), while Vulkan 1.1/1.2 drivers fail the version
check and fall through to `M2V_SMALL_FLOOR=1` with `gpu-host --adapt`, which keeps
`backboardd` on the CPU (`--gpu-not backboardd`). The CPU compositor needs the same
standard-gamut PNG snapshots in adapted mode as in services-only mode.

On Vulkan 1.1 and 1.2, the adapter implements the Vulkan 1.3 operations used by
metal2vulkan through extensions or equivalent older commands. Device creation
still checks features such as buffer device addresses, timeline semaphores
and descriptor indexing, and the small floor still needs 512 invocations per
compute workgroup. A version number alone cannot establish compatibility.

## The development boot

```sh
scripts/gpu-sources.sh          # work/src: the pinned GPU sources
scripts/build-gpu.sh            # build/gpu: dist (the library), bundle, host
scripts/build.sh                # ikernel
scripts/build-apk.sh            # the app (its package carries the display's relay)

export ANDROID_SERIAL=...       # the phone
adb install -r build/apk/idroid.apk
scripts/boot-gpu.sh             # scripts/boot-gpu.sh stop
adb shell am start -n dev.idroid.panel/.MainActivity
```

`boot-gpu.sh` expects the device as `scripts/boot.sh` leaves it (the root file system in
`/data/local/tmp/idroid/root`, the registry, a Data volume): a second copy of the
firmware beside the app's, 28 GB. The app must not be booting iOS itself: it shows this
system's frames when it is opened after the boot and has no firmware of its own
(`scripts/demo.sh` not run on this device). A device with the app's firmware alone needs
none of this: the tests and the measurements below take the app's (`IDROID_TARGET=app`).

What the boot switches off, and why, is in `scripts/boot-gpu.sh`: Core Animation's
precompiled pipelines, compressed images and compute blurs and variable blurs (it blurs with
render passes), the GPU for `cameracaptured`, SwiftUI's RenderBox on the GPU.

On iPhone and iPad, GPU composition uses `CA_VIBRANT_CLAMP_LIMIT=1` to keep
vibrancy within the range of the 8-bit framebuffer. Core Animation applies
the limit before blending the highlight over a pressed button. Clipping only
at the final store can turn both the Back arrow and its background white.

## Display timing

Pass `HOST_FLAGS=--trace-frames` to a development boot to log each host display
request, including timeouts and refused pictures. It is independent of `-v` and
`--trace`: it adds no command-buffer scan. With the switch off there are no extra
clock reads, trace allocations or log writes. Use short diagnostic windows and
measure animation performance again with the switch off.

Each `frame:` line names the request (`swap` or `present`), IOSurface ID, `swap_ns`
(the kernel's SwapEnd timestamp), wait/release event names and values, and the
control-ring present `seq`. Reused surface IDs do not identify a frame; use
`swap_ns` and `seq`. `state` is `drawn`, `refused`, `pending` after a timeout, or
`none` when no copy was attempted (including a wait that failed). An individual present
reports wait and release as 0:0. `result` is `gpulink::SwapResult` for a swap,
or the IOReturn status for an individual present.

Clearing the display: an individual present of surface 0 hides the app's layer and
clears what was shown, recording the present mutex and the posted present 0
(`state=none`, result 0, nonzero `seq` when something was shown). A swap or present
whose display shows nothing falls back to the same clear and records the lock plus
the posted present 0 (nonzero `seq`) or, when nothing was shown, no post (`seq` 0).
Its `result` is the request's own status: an individual present reports
kIOReturnUnsupported (0xe00002c7), and a combined swap reports SwapResult::Panel (0x2,
the host declined the picture); only a successful release reports 0x5. A clear has no
copy wait, so its Notified stamp is 0.

The seven `ns` values use CLOCK_MONOTONIC, in this order:

1. Request handling started, after validation and placement for its thread.
2. Producer event wait returned (immediate for an individual present).
3. The present mutex was acquired (for a clear, inside `present_none`).
4. The present was posted to the control ring (for a clear, present 0).
5. The copy wait returned and its state was observed, holding the mutex again.
6. Present returned, including frame hints and periodic thread placement.
7. Request handling finished, including the combined swap's release. The -v swap
   end time and this stamp are both read before either log line is written, so
   formatting the -v summary is not part of the release interval.

Zero marks a stage that was never reached. Subtract adjacent nonzero stamps for
producer wait, prechecks/lock contention, post work, window-copy wait, present
cleanup/hints, and release work. The copy interval includes scheduling and mutex
reacquisition; it is not GPU execution time or physical panel presentation. The
gap from `swap_ns` to the first stamp includes the kernel display queue and IPC.
`--log frames` retains its existing aggregate and `a+b` format. Pair with the
command-buffer trace or runtime pass sampling when investigating rendering
before SwapEnd; this display ledger does not measure walk/begin CPU work.

### Capturing on a device

Keep the diagnostic window short, then remove the option so the next host boot
is back to its defaults. For the app (its `files/` directory):

```sh
adb shell -T "run-as dev.idroid.panel sh" <<'EOF'
set -e
if [ -e files/gpu-host.args.before ]; then
  echo 'files/gpu-host.args.before already exists; restore it first' >&2
  exit 1
fi
if [ -e files/gpu-host.args ]; then cp files/gpu-host.args files/gpu-host.args.before; fi
if [ -s files/gpu-host.args ] && [ -n "$(tr -d '\n' < files/gpu-host.args)" ] && [ "$(tail -c 1 files/gpu-host.args)" != "" ]; then
  printf '\n' >> files/gpu-host.args
fi
printf '%s\n' --trace-frames -v >> files/gpu-host.args
EOF
# Restart the app so its host takes the new arguments, then:
#  - animation: swipe or open/close an app so swaps run;
#  - blanking or backgrounding: the app hides its display; the requests record
#    state=none (an explicit clear is surface 0 with result 0; a hidden-display
#    fallback reports IOReturn 0xe00002c7 for an individual present, or swap 0x2).
adb shell run-as dev.idroid.panel cat files/gpu-host.log > gpu-host-trace.log
adb shell "run-as dev.idroid.panel sh -c 'if [ -e files/gpu-host.args.before ]; then mv files/gpu-host.args.before files/gpu-host.args; else rm -f files/gpu-host.args; fi'"
```

For a development boot, use `HOST_FLAGS='--trace-frames -v' scripts/boot-gpu.sh`
and collect `/data/local/tmp/idroid-gpu/host.log` instead. The app's host log is
`files/gpu-host.log`; `-v` is optional and only adds the existing summaries.

Animation produces `op=swap ... state=drawn result=0x5` lines (and individual
pictures `op=present ... state=drawn result=0`). An explicit clear produces
`op=present surface=0 ... state=none result=0` with nonzero Locked and Posted
stamps, whose `seq` names the present 0 posted to the control ring. A swap or
present whose display shows nothing appears as `state=none`, with `result` 0x2
for a swap or 0xe00002c7 for an individual present, and `seq` 0 when nothing was
shown. After removing
`files/gpu-host.args` and restarting (or booting with `HOST_FLAGS=-v`), the same
actions produce no `frame:` lines: `grep -c 'frame: ' gpu-host-trace.log` is 0
while the host's ordinary lines remain.

## Tests

```sh
scripts/build-guest.sh                           # tests/guest: metaldev, metaltri, metalsurf, metalblur, metalfetch
scripts/test-gpu.sh /usr/local/bin/metaltri      # a triangle and a compute pass, read back
scripts/test-gpu.sh --record /usr/local/bin/metaldev   # a device object from the record
scripts/test-gpu.sh --script gpu/tests/regress.sh      # ikernel's tests with a host beside them
scripts/test-gpu.sh --script gpu/tests/stress.sh       # several at once, one killed in flight
scripts/test-gpu.sh --script gpu/tests/kill.sh         # killed at points of its run
```

`test-gpu.sh` runs a program with a host of its own (its own socket and directory), this
build's, beside whatever system runs on the device. With `IDROID_TARGET=app` in the
environment it does so on the app's firmware and as the app's user: ikernel, the host and
the library go to the app's `files/dev` and run from there, so the package is not
involved and a change needs no new one. The Metal bundle is the root's, shared with the
system of that root: the script puts the build's there where it differs and refuses while
that system runs. `gpu/tests/lib-tests.sh` runs the library's own tests on the device.

`tests/guest/metalfetch.m` is the attachment-read test: a fragment function that reads
the colour it draws into (`[[color(n)]]`), checked pixel by pixel against what Metal
leaves. Its arguments shape the pass after the one Core Animation composites in:

```sh
# metalfetch [WIDTH HEIGHT [FORMAT [CELLS [ROUNDS [HEAP [THREE [SURFACE [SHORT [OVERLAP [PLAIN [MIXED [NOSEED [BLEND [READ0 [TILES [DRAWS [ROUNDED [SMALL]]]]]]]]]]]]]]]]]]
scripts/test-gpu.sh /usr/local/bin/metalfetch 512 512 115 4 2                                  # the plain shape
scripts/test-gpu.sh /usr/local/bin/metalfetch 1170 2532 80 10 2 0 1 1                          # three attachments, over a surface
scripts/test-gpu.sh /usr/local/bin/metalfetch 256 256 80 4 4 0 1 1 0 0 1 0 1                   # NOSEED: unloaded scratch reads
scripts/test-gpu.sh /usr/local/bin/metalfetch 256 256 80 4 3 0 1 1 0 0 1 0 1 0 1 4             # READ0 + TILES: overlapping primitives
scripts/test-gpu.sh /usr/local/bin/metalfetch 1168 2528 80 1 2 0 1 1 0 0 1 0 1 0 1 0 30        # DRAWS: long pass over colour 0
scripts/test-gpu.sh /usr/local/bin/metalfetch 1168 2528 80 1 8 0 1 1 0 0 0 0 1 0 1 0 1 0 1   # SMALL: load colour 0 under a tight scissor
```

`SMALL` draws into 1/8 of each cell on both axes. With `READ0` and `NOSEED`, the first
round clears the stored output and subsequent rounds load it, with no full-frame seed draw.
Check every pixel, including those outside the scissor. For GPU timings compare the
`Load+Store` rounds with `HOST_FLAGS='-v --env M2V_TRACE_PASSES=1'`.

`THREE` gives the pass three colour attachments as Core Animation's have (the stored one,
then `RGBA16Float` and `R32Float` neither loaded nor stored), `SURFACE` renders into an
IOSurface's texture, `HEAP` puts the target in a heap, `SHORT` attaches only the first two
colours while the shader reads all three, `OVERLAP` makes each reading draw two triangles
over each other (Metal orders them in primitive order), `PLAIN` makes the two scratch
attachments Private rather than Memoryless, `MIXED` puts draws that write colour 0 alone
between the reading ones, `NOSEED` omits the seeding draw so the first fetch reads an
unloaded attachment, `BLEND` enables colour blending alongside in-place reads, `READ0`
reads and carries colour 0 across rounds with `MTLLoadActionLoad`, `TILES` draws each
reading step as `K` overlapping passes of 8×8-pixel tiles in a single draw, and `DRAWS`
sets the number of reading draws per cell. Every combination passes with 0 wrong pixels on
the Adreno 840 with the in-place attachment-read fixes below.

## Measuring frame rates

```sh
gpu/perf/boot-wait.sh           # boots with --log frames, opens the app, unlocks
gpu/perf/cpu.sh                 # until it shows the system quiet (a few minutes)
gpu/perf/drag.sh                # Home Screen pages; `drag.sh settings` scrolls Settings,
                                # `flick` flings the pages, `ends` flings past the last and first
```

All three take `IDROID_TARGET`: with `app`, `boot-wait.sh` has the app boot its own
system anew (the frame log, and the panel link on TCP for `scripts/panel.sh`, through
`files/ikernel.args`, for that boot), and the other two read the app's log and processes.

`drag.sh` prints ikernel's swaps a second and the frames on the glass. It needs root on
the phone, and its coordinates are one phone's. It saves overlapping snapshots of the
panel layer's SurfaceFlinger timestamps in `build/gpu/latency.txt`. Run
`python3 gpu/perf/present.py build/gpu/latency.txt` to measure them again. The rate is
the number of intervals from the first new frame to the last divided by their span,
including stops between swipes. The first presentation of a ready buffer counts once,
as does a refresh. A changing period or a lost window invalidates the run. This measures
presentation cadence. Timing from finger down to lift also needs the input timestamps.

Run `python3 gpu/perf/gaps.py build/gpu/latency.txt --min-ms 50` to count gaps at least
50 ms long and locate the five longest. The offsets start at the first presentation.
The final timestamp is the next frame's actual presentation in nanoseconds. Its
ready-to-present time can start before the gap. It is unknown when several buffers
share that refresh or the reported ready time follows presentation. Those frames still
count towards cadence. A pause between gestures also produces a gap, so compare with
the input or rendering trace before attributing one to the GPU.

For a sustained 120 Hz check, keep the app in front, confirm the actual period in each
snapshot (about 8.33 ms) and keep the same guest size and scale across builds. Record the
temperature at both ends. Compare a drag between pages separately from a drag past the
first page, where Today and its widgets also appear.

On Android 12 and later, a phone's single-finger drag past touch slop can wait for
SurfaceFlinger to commit the preceding buffer. Only the display listener waits, for
at most one refresh, when the guest and display rates match at 90 Hz or above. Each
move renews this policy for 40 ms without extending a pending wait. A flick at lift
gets the existing half-refresh limit. A new touch or another finger cancels the wait.
Compare ready-to-present time as well as frame rate when testing the policy. That
interval excludes the input, guest and rendering work before the buffer became ready.

Things that make the numbers lie: a system just booted (busy for minutes); a warm phone
(it holds its processors' clocks down); a vendor that caps the refresh rate (MIUI: 60 Hz
at night, and 60 Hz whenever the screen is not being touched through Android's input).

For a root-free run with the app's own GPU host, open the first Home Screen page
in portrait. Run `gpu/perf/app-drag.sh` to drag toward the next page or
`gpu/perf/app-drag.sh widgets` to drag toward Today View. Return to the first
page before each run. The script checks focus before each swipe and drags six
times each way. It skips the first display interval, which can include idle time,
then reports frames delivered to the app divided by elapsed sample time.
Where SurfaceFlinger reports presentation timestamps, the script also prints
the rate and median and 95th-percentile frame gaps from the end of the run (up
to 127 gaps). These are the frames Android presented on the panel layer.
The compositor's render passes per posted command buffer, GPU time per
completed buffer, and mean swap wait and copy times come from separate log
intervals that can overlap the start and end of the run.

Without root, `gpu-host`'s log counts the frames the window sent to the app's layer each second
(`the display: N frames to the app`), and `adb shell input swipe` drags
([docs/gpu/powervr.md](../docs/gpu/powervr.md) says how, on the Pixel 11 Pro).

`gpu-host -v` (the default) logs once a second per client its calls and the GPU's time,
and each second's frames from the compositor's swap to the window's picture (the frame hint);
`HOST_FLAGS=--trace` a line per command buffer; `kill -USR1` of the host dumps its rings
and queues to its log. In the line of calls, `asleep for completions` is no load and no
stall by itself: the process's completion thread sleeps in that call (`4/0x107`) until a
command buffer completes, so it takes about a second of every second at any frame rate.
`--no-frame-hint` runs the host with no performance hint session
(`gpu/host/frame_hint.hpp`), which keeps the CPUs of the host's threads fast while frames run
long: compare the two on a phone whose governor holds its CPUs slow. iOS's own frame threads are
under the hint too, in a second session (`the frame hint: a session of iOS's N threads`): ikernel
names the thread that gives the compositor's swaps and the main thread of each process spawned as
an app (`kFrameThread`).

`gpu-host --env M2V_TRACE_PASSES=16` samples one in 16 Metal command buffers. The
`m2v-passes` line on retirement gives CPU recording, commit, scheduling and retirement
times, GPU start and duration, then render encoders (`R`) and compute dispatches (`C`).
Times are in nanoseconds. Without calibrated command-buffer timestamps, `start=? ns=?`
leaves the per-pass durations available from their own query pairs. A missing pair
shows `?` for that interval. Each colour lists its slot, texture index, format, storage,
Metal load and store, then initial Vulkan load and store numbers. For example
`DontCare+DontCare>1+0~6@0` means clear and initially store, final discard mask 0x6
(slots 1 and 2), no interruptions. The mask and interruption count apply to the whole
render encoder. Each interval includes preceding GPU stalls. A sample fits 256 intervals
and reports truncation. Leave the variable unset for frame-rate comparisons.

For a device loss, use `--trace-pipelines` to log the guest pipeline IDs and their
shader names at creation. Match a pipeline state ID in the driver's outstanding work
to a `pipeline 0x…` line from the same run. This works even if the command buffer
never completes. It does not trace draws or identify which instruction faulted.

`--trace-draws` is `--trace` with each render pass opened up: the fragment function of
every pipeline the pass sets, with `*N` for the draws made with it, the scissors, the
fragment textures and every colour attachment. A pass reads

```
#68/f80i+1#69/f115p/--+2#6a/f55p/-- R1170x2532/LS {fixed_frag_lph_cph} s0,0+1170x2532*4 …
```

— colour 0 is object `#68`, pixel format 80, made from an IOSurface (`i`), loaded and
stored; colours 1 and 2 are Private textures (`p`) of formats 115 and 55 that the pass
neither loads nor stores. The letter after a texture's format says how it was made: `p`
on its own, `h` in a heap, `b` over a buffer, `l` linear over one, `i` an IOSurface's,
`m` managed, `s` shared, `x` a shared one opened, `v` a view; upper case for Memoryless.

`--env NAME=VALUE` sets an environment variable before the library is loaded, for the
library's own diagnostics in a working copy. In the app both go in `files/gpu-host.args`,
one per line, which replaces the host's `-v` for that boot.

## Frame timing

For an opt-in trial on Android 13+, pass `--adaptive-phase` to ikernel. The app
looks up the Android FrameTimeline matching the swap's target and marks the
transaction with its vsync ID if its deadline is still ahead. It keeps the
existing desired presentation time. Feedback goes back only for an identified
swap. The spare time is the earlier of the Android deadline and actual latch
less the later of transaction preparation and acquire-fence readiness. A late
presentation cannot report positive spare time.

`kernel/frame_phase.h` estimates the lead needed by recent slow frames and
reserves headroom for their variation. It moves the guest beat gradually.
The measured latch lead still drives the refresh selection in `FramePace`.
Missing deadlines, mismatched refresh rates and old peers provide no samples.
After a window without usable samples the original measured phase applies.
Fixed lead and disabled pacing take precedence. Compare the same gesture with
and without this option, measuring input lag and long frames separately.

A frame's way from Core Animation's beat to the glass crosses two compositors, and takes
about one refresh at 60 Hz: backboardd's render thread, the host's translation, the GPU
(10 ms and more for a screen of blurs on a phone's GPU), the draw into the display's image,
and SurfaceFlinger. Three things keep the frames one to a refresh on that way:

- **The beat is the screen's.** The app reports when each frame reached the glass
  (`kernel/display_link.h`, 'IDPT': the present fence's time, and the lead SurfaceFlinger
  took the frame by). ikernel answers IOMobileFramebuffer's frame info with those times
  less the lead (`kernel/iokit.cpp`, `frame_info_tell`), and Core Animation keeps its beat
  by them, so a beat falls where SurfaceFlinger takes a frame and not somewhere in the
  refresh. `--glass-lead US` moves that phase for experiments.
- **Each picture is kept to its refresh** (`kernel/frame_pace.h`). Left to itself, a way
  of about one refresh puts one picture just before SurfaceFlinger takes them and the next
  just after: two in one refresh, the first never seen, and none in the next. Each swap says
  which refresh it is for (its requested presentation time); the host sends that time ahead
  of the frame ('IDTM') and the app gives it to SurfaceFlinger as the transaction's desired
  present time, so a picture that is early waits for its refresh. The cap remains two
  sixtieths of a second in all (one refresh more at 60 Hz, three at 120 Hz, none at 50 Hz
  or slower). `ikernel --no-frame-pace` shows every picture as soon as it can be.
- **A frame's transaction is its buffer and nothing else** (`app/jni/display.c`): the
  layer's place, order and visibility and the cursor's go to SurfaceFlinger only when they
  change. That is the kind of transaction SurfaceFlinger takes while the frame's GPU work
  is still going, leaving the display to wait for its fence, so a frame has until the
  display's deadline rather than the compositor's wake-up some milliseconds before it.

With pacing enabled, even without `--adaptive-phase`, the host timestamps each
identified image just before sendmsg. The app reports the time from readiness
to presentation ('IDSL'). Readiness is the later of transaction preparation
and the acquire fence signal. The presentation wait cancels when the host
subtracts this interval from send-to-presentation time. After four valid
samples, FramePace estimates delivery cost using the lower 90th percentile
of the last 32 samples. An old host's reply can help estimate recovery but
never contributes to this distribution. `--log frames` prints the individual
measurement in `frame phase:` and the rolling budget in `frame pace:`.

Three missed or predicted late frames in the last six feedback records at
the current depth add one refresh. To remove one refresh during motion,
16 consecutive frames must have enough time to reach the earlier latch with
at least 1/12 refresh to spare. When Android deadline data is available,
the same margin must hold there too. A pause of four refreshes lets four
such frames suffice. A gap of 120 refreshes or a change of guest period
resets the estimate and depth. Only frames issued at the current depth
contribute to these decisions.

Each side says what it does, so an ikernel, a host and an app of different builds still show
frames. The app says in 'IDSH' whether it tells glass times and keeps frames to their times. A
host from before the swap's id and time refuses a swap that carries them, and is asked again
without them (`kernel/gpu_link.h`, `ask_swap`); the swaps it shows are reported to iOS with no
time, as the panel link's are, so the beat runs as it did before. And the host gives a frame
its swap's time, and tells the screen's time of it, only where it knows whose the image is
(`gpu/host/swap_images.hpp`): one that more than one present may have made (a present's wait
gave up, or the image was queued after the next present was posted) goes to the screen with no
time, and the earliest swap it may be of is reported with none, in its frame's turn.

## Finding out what happens

- `adb shell kill -USR1 $(adb shell cat /data/local/tmp/idroid-gpu/host.pid)`: the host's
  rings, queues, each buffer's operations, the display's events and the surfaces, into
  `host.log`. `-USR2`: every thread's frames; one at a time (sampled every 130 ms, it
  ended the host once). The app's host: `adb shell run-as dev.idroid.panel sh -c 'kill
  -USR1 $(pidof libgpuhost.so)'`, into `files/gpu-host.log`.
- `adb shell kill -30 PID`: a guest process's threads, into `boot.log`
  ([docs/development.md](../docs/development.md)); the app's, as the app's user, into
  `files/ikernel.log`.
- `HOST_ENV='REIMS_VGPU_LOG=warn,reims_vgpu::trip=debug'`: the library's own times for
  each stage of a command buffer (it costs frame rate).
- `ikernel --log frames`: besides the swaps, each process's `gpu calls:` line gives the
  time spent in calls, the slowest selector and the count returning an error. Match the
  host PID to the client in gpu-host's log. Completion waits (0x107) are excluded.
- `tests/guest/metaltri.m` also builds and runs on a Mac against the Mac's Metal: what a
  test expects is worth checking there before the transport is blamed.

## Things to know

- The frames go to the app's layer only while the app is in front; while the app is
  connected in the background, presents are paced to about 2 per second and the panel
  link gets those copied pictures (with no app connected they fall back to the panel link
  at full rate). `adb install` ends the app and moves the
  package, and with it the relay; the host starts the relay anew from where the package
  is then, so opening the app again is enough.
- With frames on the display link, a panel link client's `shot` gets a picture only once
  the screen stands still.
- Some phones refuse `adb shell input` (no INJECT_EVENTS for the shell): drive iOS with
  `scripts/panel.sh`, look at the screen with `adb exec-out screencap -p`. The app's system
  serves the panel link on TCP only with `--panel-port 27042` in its `files/ikernel.args`.
- Where a boot ends at a lock screen: `scripts/panel.sh wake sleep 1.5 swipe 0.5 0.995
  0.5 0.35 0.2` unlocks.

## In-place attachment reads (`gpu/patches/metal2vulkan`)

The attachment feedback loop requires `VK_EXT_attachment_feedback_loop_layout`,
`VK_EXT_attachment_feedback_loop_dynamic_state` and `VK_KHR_dynamic_rendering_local_read`
with their respective features. A draw enables the loop for colour only when it
reads through it. Tile-image reads also require `VK_EXT_shader_tile_image` with
colour reads and accelerated coherent access.

Without the loop (as on the Adreno 840 and Mali-G715), `metal2vulkan` uses a Vulkan
render pass object. When the colour attachments support input usage, Metal's framebuffer
fetch (`[[color(n)]]`) reads the current pixel with `subpassLoad` in `GENERAL` layout.

Four changes to `metal2vulkan` brought the App Library comparison against
the copy-form reference from about 73,662 differing pixels to zero.

- Clear `DontCare` colour loads to zero.
- Without the feedback loop, [upstream](https://github.com/steelbrain/metal2vulkan/pull/62)
  enables `VK_EXT_rasterization_order_attachment_access` where available. With this
  feature, iDroid skips per-draw barriers after the first load-to-read barrier.
- Always order the load before the first in-place read with a `BY_REGION` barrier.
- On Qualcomm proprietary drivers, use two subpasses for single-sample passes with at least
  one colour attachment. This avoids the Adreno FlexRender direct-mode and GMEM mismatch
  that also affects `VK_KHR_dynamic_rendering_local_read`.

An uninterrupted pass with a stored or resolved output can omit the final
write-back of cleared or `DontCare`-loaded `Memoryless` colour, depth, and
stencil attachments whose Metal store is `DontCare` or `MultisampleResolve`
(keeping the resolve attachment's store). On both the render pass object path
and dynamic rendering (`VK_EXT_attachment_feedback_loop_layout`), the first
drawing subpass records into a secondary command buffer (inheriting the render
pass or `VkCommandBufferInheritanceRenderingInfo`). This lets the primary choose
compatible store ops (`VK_ATTACHMENT_STORE_OP_DONT_CARE` on uninterrupted end,
or `VK_ATTACHMENT_STORE_OP_STORE` on interruption) after the draws. A barrier,
feedback layout move, or copy that interrupts rendering flushes with the
original stores before the next load. The initial zero clear, subpass ordering
and load-to-read dependency stay in place. Late colour, depth, or stencil store action changes, queries, additional planes, stand-in or copy-out resolves,
`StoreAndMultisampleResolve` and layered rendering keep their stores. Pass traces mark omitted stores as `~<colour_hex>` with an optional `:d` / `:s` / `:ds` suffix for discarded depth/stencil.

When the decoder can bound every draw by the union of its scissors, both
dynamic rendering and render pass objects can clip a scratch colour clear to
that area. This requires a final discard of the scratch colours, a load for
every retained colour, one sample, and no resolve, depth or stencil attachment.
The area expands to tile boundaries. A visible clear, late store change or
interruption keeps full coverage of the clear.

For ARM Mali drivers that report `VK_EXT_robustness2::nullDescriptor` (tested on
Mali-G715 `v1.r54p3` / Pixel 9a and Mali-G2 Ultra NX `v1.r56p0` / MT6995),
`gpu/patches/metal2vulkan` makes five optional features per-device instead of part of the
required floor (`robustImageAccess2`, `shaderClipDistance`,
`shaderTessellationAndGeometryPointSize`, `multiViewport`,
`vertexPipelineStoresAndAtomics`) and allows `VK_EXT_external_memory_host` pointer imports
to fall back to non-coherent `HOST_VISIBLE` memory types (preferring `HOST_CACHED`) on
`aarch64` Android with `VK_DRIVER_ID_ARM_PROPRIETARY` when `Shared` coherence is active
and `vkMapMemory` maps the imported pages in-place at the caller's pointer (leveraging
ARMv8/v9 PIPT data caches so `Coherence` flush/invalidate covers cross-process `memfd`
aliases). Other platforms and drivers keep the `HOST_COHERENT` requirement and copy fallback.

For direct non-coherent imports, `EscapedCopies` needs no CPU copy. A command that
can read through an address outside its bindings declares the block with
`declare_read_block` for a flush before submission. A possible write uses `use_heap`
and also invalidates the block on completion. Declaring a heap alone costs no cache
maintenance. Bound buffers and textures still name their own ranges.

For coherence diagnostics, enable the library's timeline with
`gpu-host --env REIMS_VGPU_TRACE=/absolute/writable/path` alongside the host's
other arguments. It writes `rtmetrics` at commits and completions, at most once
every 50 ms. The host's `--trace` flag enables its command-buffer log; it does not
enable this library timeline. Each `rtmetrics` event appends seven cumulative
values after its original 18 values: flush nanoseconds, invalidate
nanoseconds, flush calls, flushed bytes, invalidate calls, invalidated bytes and
failed calls. The counts line also exports `rt-shared-flush-ns` and
`rt-shared-invalidate-ns`. Difference samples from the same runtime device to measure
an interval. The times are wall-clock durations inside the Vulkan calls, including
driver waits; they do not measure CPU work or locks around the calls.
These two count exports are enabled in ordinary builds: each reims metrics fold
processes two more cumulative values and adds their positive rises to the counts.
They reuse runtime timings already collected and add no clock reads or Vulkan
calls. With the library timeline enabled, each `rtmetrics` event also serializes
the seven extra values.

A diagnostic library built with `--features reims-vgpu-vulkan/coherence-trace` also
writes `m2v-coherence` stderr records before and after each settle. `at_ns` uses
the runtime host clock; `id` pairs that settle's records across threads and `point`
names its site. `raw_ranges/raw_bytes` describe source declarations, including repetitions;
`atom_ranges/atom_bytes` describe them after non-coherent atom alignment; and
`union_ranges/union_bytes` describe the mapped ranges submitted to Vulkan. The
after record includes `flush_ns/invalidate_ns` and per-call failure flags. Empty
settles report zeros. Provenance survives intermediate unions and duplicate
elimination. With this feature off, the runtime carries no provenance fields or
extra range traversal; this does not remove the two ordinary reims count exports.
The diagnostic feature adds storage and synchronous log I/O, so use it to inspect
range amplification and overlap, then measure performance with it off.

The detailed records cover settles only. Flush-only calls before submissions,
staging uploads and zero-source initialization contribute to the cumulative
metrics without a matching detailed record. The device-wide metrics include
runtime-owned Shared-pool allocations as well as imported memory. On Adreno 830,
nonzero coherence calls may therefore come from a cached non-coherent Shared
pool even when direct non-coherent imports are unavailable. Check the selected
memory properties and per-point counters before attributing that cost to imports.

`logicOp` and `dualSrcBlend` are optional too in iDroid's metal2vulkan profile. A driver
without them (Mali-G720 and Immortalis-G925 report neither) is above the floor where it meets
the rest of it: the translator still takes `Copy` and `NoOp` without a logic operation, and
refuses only a pipeline that asks for another logic operation, or whose fragment function
declares a second colour output (`[[color(0), index(1)]]`), whether or not a blend reads it.
Only that pipeline fails, not the device.

See [docs/gpu/in-place-attachment-reads.md](../docs/gpu/in-place-attachment-reads.md) for
the full root-cause breakdown, standalone Vulkan reproducer table, compatibility
invariants, and performance analysis.

On devices without rasterization ordering, eligible single-sample draws that use
`[[color(n)]]`, or whose extended-range blend is computed in the shader, restart
the render pass once, then draw one instance at a time and, in a triangle list,
one triangle at a time. An in-pass barrier lets in-place reads see earlier
instances' and triangles' writes. Core Animation clears, fills and blits a path's
coverage with instanced strips that read it in place: drawn whole, their instances
race, and the magnifying glass of a Liquid Glass search field vanishes from whole
frames.
The restart is left out where the draw before, in the same rendering instance,
was itself a split draw that fetched all the colours this one fetches.
The in-pass barrier orders the first piece just as it orders later pieces.
The `reims-vgpu: passes over` line in the GPU host's log counts skipped
restarts.

After the first split, a 4 × 8 grid tracks the union of the scissors of
intervening ordinary colour draws. A later split can skip the restart when
it shares no grid cell with those draws. Their cells stay marked across
disjoint splits. A possible overlap or an untracked draw requires a restart.
The new split must also fetch only colours the preceding split fetched.
Each piece still has its original in-pass barrier.

An eligible fetch recorded whole, such as a single triangle, still restarts
after an ordinary draw, even across a disjoint split. On the Adreno 750 the
in-pass barrier alone does not always show it what that draw wrote.

Both split and whole draws restart when they begin fetching another colour.
For example, Core Animation fetches colour 0 to populate colour 1, then
fetches both. On Adreno 750, the in-pass barrier alone can leave the first
read of colour 1 stale, hiding the Back arrow in Settings.

Draws with visibility results are excluded from both splitting and this restart
workaround. A non-indexed draw whose vertex shader reads draw bases stays whole,
but it can still restart the render pass after an ordinary draw if it meets the
conditions above. Instances stay together where the vertex shader reads draw
bases or a vertex buffer steps by other than one instance.

## Two-plane textures and buffer copies

The runtime renders into `RGB8_444_2P` and `RGB8_420_2P` through an `RGBA16Float`
image allocated on first use. For [4:2:0](https://github.com/steelbrain/metal2vulkan/pull/57),
the store writes the green plane at full size and averages blue and red over each
2 × 2 group for the other plane. A render target of `RGB8_420_2P` needs even
dimensions. The converted `YCBCR8_420_2P`, `YCBCR8_444_2P` and `YCBCR10_420_2P`
formats also render through a float image. A store converts its colours back
to the planes using the texture's range and matrix. On Adreno 840 the [integer conversion
fix](https://github.com/steelbrain/metal2vulkan/pull/55) covers reads, nearest samples
and gathers. Linear filtering uses the device's plane samples.

Photos requests `ShaderRead | ShaderWrite | RenderTarget` on a two-plane photo.
Camera requests `ShaderWrite | RenderTarget | PixelFormatView` on an `RGB8_420_2P`
target. The [texture keeps the declared usage](https://github.com/steelbrain/metal2vulkan/pull/60).
Its planes support reads. A shader write through a slot still lacks a storage
element. A converted 4:2:0 texture of odd width or height can be created and read,
but the runtime refuses a render pass into it.

For a WebKit mask that multiplies an `RGB10A8_2P_XR10` destination, the
[fixed-function blend](https://github.com/steelbrain/metal2vulkan/pull/58)
clips the mask to `[0, 1]`. Where the device orders colour attachment reads,
iDroid multiplies in the fragment shader to preserve the wider range.
With destination codes `(512, 256, 984, 191)` and a mask of
`(1.25, 0.25, -0.25, 0.5)`, that path on Adreno 840 and native Metal on M4 Pro
both produced `(544, 352, 234, 96)`. The alpha plane blends separately.

When host pages need a copy, binding a vertex or fragment buffer syncs the
whole buffer, including the bytes before the binding offset. A draw marks
only the active pipeline's writable slots for writeback. Upstream's
[block check](https://github.com/steelbrain/reims-vgpu/pull/273) can also
rule out writes to an entire block. The first writable use of each 4 KiB
chunk still needs a snapshot even when the bytes match.

A `replaceRegion:` upload through a staging buffer can return before the GPU
finishes the blit. With `COMMIT_ORDER` and `SURFACE_ORDER`, the copy queue
signals its timeline and each other queue waits on the GPU for the latest
published upload. Commit order alone let a concurrent `metaltri` reader on
Adreno 840 see the previous pixels. The bundle waits for completion on the
CPU for readback, shared exports, reserve reuse and uploads it cannot publish.

A `set_bytes` copy read as a 64-bit integer exposed a separate compiler issue on
Adreno 840. See [splitting a 64-bit integer on Adreno 840](../docs/gpu/adreno-integer-words.md)
for the two Vulkan operations that separate the words without losing bits.

On Linux and Android the completion thread can wait on a submission's
`SYNC_FD` and a host wakeup `eventfd`. This avoids busy polling in some
drivers' timeline waits. The thread uses the timeline wait when it needs to
watch event semaphores or the device cannot export a fence for that submission.

## What does not work yet

- In the app: tried on one phone, with a Data volume that had booted before. The first
  boot of a new Data volume with the GPU, and a device whose GPU the library refuses,
  have not been run.
- `cameracaptured` gets no GPU, Core Animation's precompiled pipelines and compressed
  images are off. The Android app enables SwiftUI's RenderBox on the GPU (`RB_DISABLE_GPU=0`)
  by default on full-floor system Vulkan drivers with full compositor acceleration (verified
  clean on Galaxy S25 / Adreno 830 with the system driver; Turnip SAFE on Adreno 830 still
  exhibits rendering corruption and excessive render-pass restarts, so bundled Mesa drivers
  and small-floor/adapter modes keep `RB_DISABLE_GPU=1`). The development boot script
  (`scripts/boot-gpu.sh`) keeps `RB_DISABLE_GPU=1` by default.
- Core Animation's compute kernels are slow on Adreno (an imageblock is emulated with
  threadgroup memory and barriers). Its blurs, and its variable blurs' base-mip copy and
  downsample, are switched to render passes for that (on a Mali-G715 one variable-blur kernel
  pass took 9 to 16 ms); the backdrop's capture still runs as a kernel.
  `tests/guest/metalblur.m` times one of the kernels by itself.
- On Adreno 840, linear sampling of `YCBCR8_444_2P` at 3840 × 2160 can exceed the
  runtime test's tolerance of 1.5/2048 at a texel centre. At (31, 0), a standalone Vulkan
  sample of the luma plane gives code 135.375 where a direct read gives 135. This also
  reproduces the red-channel difference after conversion (0.15916002 versus 0.15722656).
- On the same Adreno 840 (driver `0x8034a003`), the runtime test placing an
  `RGBA8Unorm` render target in a Shared heap fails with `Gap::HeapTexture`.
  The image accepts memory type mask `0x1`. The heap uses a type with mask
  `0x40`. The device also reports this mismatch on unpatched metal2vulkan.
- In `gpu-host`: surface seeds and refills, dormant blocks and the copying form of the
  surface block call are not offered.
- The library's own tests on the Adreno 840: 2850 of 2871 passed when the port was made
  (`gpu/tests/lib-tests.sh`).

## The library on a Mac

Not needed for the phone. The library and the bundle also build for the Mac itself
(`cargo xtask dist`, and `make peer-test-build` in `guest/bundle`, whose `peer_tests`
runs the bundle against the library in one process: the model `kernel/gpu.cpp` and
`gpu-host` were written from is its `class Kext`). The library refuses MoltenVK there and
wants Mesa's KosmicKrisp driver beside the executable (`libvulkan_kosmickrisp.dylib`,
`libvulkan.1.dylib`), and its build wants `ld.lld` and `lld-link` on the path (the NDK
has them).

## The patches

`gpu/patches/NAME/` is this tree's changes to one upstream source as a series: unnumbered
`<slug>.patch` files (each one change with its reason, written by `git format-patch` without a
numeric prefix; duplicate slugs in the same series are disambiguated as `<slug>-2.patch`,
`<slug>-3.patch`, …) listed in apply order in `gpu/patches/NAME/series` (one filename per line,
blank lines and `#` comments ignored, applied by `git am`). In `work/src/NAME` the series is the
branch `idroid`: the pinned commit, then what `prepare.sh` does to it where there is one, then a
commit for each patch. `refs/idroid/base` names the commit the series starts after.

```sh
scripts/gpu-sources.sh          # says whether each working copy matches its patches; applies them
                                # anew where they or the pin changed and the copy holds no work
scripts/gpu-sources.sh save     # the working copy's commits -> gpu/patches/NAME/*.patch + series
```

- **A new change** is a new commit on `idroid`, its message saying what and why, with a
  `Signed-off-by:` and an `Upstream-Status:` line (below). Then `save`.
- **A change to an existing patch** goes into that patch's commit:
  `git commit --fixup=<its commit>`, then `git rebase -i --autosquash refs/idroid/base`. Then
  `save`; only the patches that changed (and `series` if the order or filenames changed) are
  written again. Inserting, reordering, or dropping a patch no longer renumbers other patch files.
- **A newer upstream commit:** change the source's line in `gpu/sources.lock` and run
  `scripts/gpu-sources.sh`. It fetches
  the commit, prepares it and applies the series three-way. Where a patch no longer applies,
  `git am` stops at that patch with the conflict in the files: resolve it, `git am --continue`,
  and `save` once the series is through. A patch upstream has taken whole is left out, and the
  script says so: `save` then drops it from `gpu/patches` and `series` (and removes `series` if
  no patches remain).
- **A patch sent upstream:** each patch's message ends with `Upstream-Status:` `Pending` (not
  sent), `Submitted <url>`, or `Inappropriate [why]` (iDroid's alone, as the first of
  `reims-vgpu`'s). Once upstream has it, delete the patch and its `series` entry (or drop its
  commit and run `save`) and move the pin past it.

The patches of a source apply in order, and a later one may build on an earlier one's lines:
`iDroid:` in a message names the commit of this repository (and its pull request) the change came
with. What `save` writes does not depend on whose git writes it, so a patch's file changes only
where its commit does.

`scripts/test-gpu-patches.sh` checks the series as commits, in working copies of its own
(`build/gpu-patches`): that they apply and read as a `save` would write them, and that each commit
compiles by itself (`cargo check` of metal2vulkan's translator and runtime and of reims-vgpu's
Vulkan and graphics crates, on a Linux host). The `GPU patches` workflow runs it where the
patches, the pins or these scripts change.

The runtime's `one_path` source check also runs under `cargo test`. In this series
it reports the existing Qualcomm and ARM driver checks and the `M2V_DUMP_SPIRV`
diagnostic in pipeline creation. Upstream requires a single path selected by
Vulkan capabilities. Keep the driver workarounds separate from changes submitted
upstream. The device-specific reasons are recorded in [GPU notes](../docs/gpu/README.md).

## Licenses

reims-vgpu and metal2vulkan are their authors', each under the GNU GPL version 2 or later
or the GNU LGPL version 3 or later, at the user's choice. The patches here are changes to
them and carry their licenses. `gpu-host` includes reims-vgpu's wire and kext headers and
links its library.

Turnip is Mesa's, under the MIT license; PanVK is JimVulkan/mali-panvk's fork of Mesa under the
MIT license, with AOSP gralloc headers under Apache-2.0; libadrenotools and its linkernsbypass
are Billy Laws', under the BSD 2-clause license. None is in this repository: `scripts/gpu-sources.sh`
fetches them, and `scripts/build-apk.sh` adds their licenses to the package's notices
(`build/gpu/driver/LICENSES.txt`).