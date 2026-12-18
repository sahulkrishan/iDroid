# Development & Debugging

Workflows for testing `ikernel`, iterating on a device without rebuilding the APK, using
`ikernel` diagnostic options, driving the panel/audio links, and avoiding common pitfalls.

For GPU development boot, GPU tests, frame-rate measurement, and `gpu-host` debugging, see
[gpu/README.md](../gpu/README.md).

## Common commands

```sh
scripts/build-guest.sh      # tests/guest -> build/guest (needs the iOS SDK)
scripts/run.sh --log missing /usr/local/bin/foundation   # run one guest program under ikernel
scripts/test-guest.sh       # run all self-checking guest and host tests
scripts/test-abi.sh         # compare ikernel's answers with XNU's (tests/abi/README.md)
scripts/test-audio.sh       # boot iOS, play a tone inside iOS, verify it on the audio link
scripts/boot.sh [options]   # boot iOS as adb's shell user, outside the app (boot.sh stop to end)
scripts/sym.sh 0x18053efd8  # resolve a guest address in the firmware's shared cache
```

## Installing an unsigned IPA that needs an app group

An unsigned IPA has no signed entitlements to tell the installer which shared container
the app expects. If the app uses `group.<bundle-id>`, supply that exact ID when installing
from a computer with a C compiler. For example, for an unsigned Firefox for iOS build:

```sh
scripts/install-ipa.sh --app-group group.org.mozilla.ios.Firefox firefox-ios-aarch64.ipa
```

The script signs the app and its bundled PlugIns extensions in a temporary copy. They
share the app group and keep separate keychain groups. The guest creates the container
on demand. Use the option again on updates and quit the old process before relaunching.
Apps that switch from private to shared storage may show first-run setup again. The
installer does not migrate data between containers.

## Device targets (`IDROID_TARGET`)

Two locations on a device can hold the firmware, selected via `IDROID_TARGET`
(`scripts/device.sh`); a third, `local`, takes no device at all:

- **`shell` (default):** `/data/local/tmp/idroid`, run as `adb`'s shell user. Logs go to
  `/data/local/tmp/idroid/boot.log` and any `ikernel` option can be passed directly to
  `scripts/boot.sh`.
- **`app`:** the Android app's own data directory (`/data/user/0/dev.idroid.panel/files`),
  accessed as the app's user via `run-as dev.idroid.panel`.

- **`local`:** this arm64 Linux machine (5.13 or later with PAuth, 4.19 or later
  without PAuth), with no device and no `adb`. `ikernel` is a static binary that
  needs only the Linux kernel, so the Android build (`build/android/ikernel`) runs there as
  it is. The firmware lives in `work/local/root` (or `$IDROID_LOCAL_DIR/root`). See
  [Running without a device](#running-without-a-device-idroid_targetlocal).

Both physical arm64 phones and the arm64 Android emulator work (the emulator renders on the
CPU).

Because an unpacked firmware is ~28 GB, one copy is enough. On a device that already has the
app's firmware installed, run tests directly against it — beside the running app system and
without killing it:

```sh
IDROID_TARGET=app scripts/run.sh /usr/local/bin/foundation
IDROID_TARGET=app scripts/test-guest.sh
```

Under `IDROID_TARGET=app`, your newly built `ikernel` is pushed to the app's `files/dev/`
and executed from there with its own `--scratch` directory (`run-as` is permitted to execute
files in the app's data directory even though the app process itself cannot), so testing a
kernel change requires no APK rebuild.

### Running without a device (`IDROID_TARGET=local`)

On an arm64 Linux machine (a server, a CI runner) the guest tests run directly:

```sh
scripts/build-fwprep.sh host
build/host/fwprep install -firmware DIR -root work/local/root -ikernel build/android/ikernel
IDROID_TARGET=local scripts/run.sh /usr/local/bin/foundation
IDROID_TARGET=local scripts/test-guest.sh
```

- `run.sh`, `test-guest.sh`, `test-host.sh` and `prepare-data.sh` support it. Booting the full
  system, the app and the GPU scripts still take a device.
- The NDK has no arm64 Linux host build and the guest tests need the iOS SDK, so
  `build/android/ikernel`, `build/guest/` and `build/host/locktest` are usually built on
  another machine and copied over; the scripts run them as they are. `fwprep` is built on
  the machine itself (Go and a C compiler).
- `run.sh` first ends the processes still running `work/local/ikernel` from an earlier run;
  nothing else of the user's is touched.

### Configuring and inspecting the app's boot

- **View iOS log in the app:**
  ```sh
  adb shell run-as dev.idroid.panel cat files/ikernel.log
  ```
- **Pass `ikernel` flags to the app's next boot:** write one argument per line in
  `files/ikernel.args`.
- **Run a different guest binary instead of `launchd` in the app:** put the guest executable
  path in `files/ikernel.run`.

### Checking Mac app registration

Build [mac-app-probe](../spikes/mac-app-probe.m) with the command at the top of the file.
Run it in Terminal inside the logged-in Mac guest. A standalone `--scratch` process doesn't
have the user's Launch Services database. Pass the app path, or omit it for Safari.

The probe compares the registered app with the specified bundle and checks whether Finder's
directory enumeration and a file reference can both reach its executable. For Safari it also
reports the HTTPS handler without opening a page or changing the default browser. Save the
`reference=` value and pass it as the second argument after restarting the guest to check that
the old reference resolves before the new lookup. Use the value from the same installation.

## `ikernel` CLI options

Options accepted by `ikernel` (via `scripts/boot.sh [options]`, `scripts/run.sh`, or
`files/ikernel.args` one per line):

| Option | Effect |
| --- | --- |
| `--log trap,missing,load,vm,path,enter,caller,frames` | What to trace: every trap, unimplemented calls, loaded images, memory operations, path translation, trap entries, callers' stacks; `frames` logs once per second the display swaps shown and how long each waited |
| `--only PROG,…` | Trace only the named programs |
| `--guest-env K=V` | Add an environment variable to traced programs (`OS_ACTIVITY_DT_MODE=1` routes `os_log` to `stderr`) |
| `--system-env K=V` | Add an environment variable to every program, whatever `--only` names (the app passes the GPU's settings this way, so tracing a few programs leaves rendering alone) |
| `--probe ADDR[:HITS[:REG:OFF[:OFF2]]]` | Log registers (and optional memory dereference) when execution hits a guest address |
| `--probe-after N` | Delay `--probe` activation until `N` traps have elapsed |
| `--poke ADDR=INSN` | Patch a 32-bit instruction at a guest address |
| `--panel-port N` | TCP port on `127.0.0.1` for the panel link, and `N + 1` for the audio link (default `27042`; `0` disables both; the app passes `0`) |
| `--panel-socket PATH`, `--audio-socket PATH` | Unix sockets for the panel and audio links, beside TCP if both are given; clients must be ikernel's user. The app passes `files/panel.sock` and `files/audio.sock` (the watch's under `files/watch/`); overriding them in `ikernel.args` moves only ikernel's end, not the app's |
| `--bluetooth-socket PATH` | [Bluetooth discovery, pairing and GATT](architecture.md#bluetooth-discovery-pairing-and-gatt) on iPhone14,7 (24B156). The panel supplies its private socket on Android 12+ with BLE. Use the iOS Bluetooth switch. A command-line kernel needs a separate socket server. |
| `--avc-decoder` | Experimental [Android AVC decoder](../spikes/avplayer/README.md) for VideoToolbox on the app's iPhone and macOS guests. Off by default. |
| `--hevc-decoder` | Experimental [Android HEVC decoder](../spikes/avplayer/README.md#exercise-hevc) for the same guests, including supported macOS Aerial movies. Off by default. |
| `--vp9-decoder`, `--av1-decoder` | Experimental [macOS video playback](../spikes/avplayer/README.md#macos-video-playback) through Android hardware. Off by default. Each decoder flag can be used independently. |
| `--pacga-trap` | On a core without PAuth, keep emulating every `pacga` in the SIGILL handler instead of rewriting the cache's trapping sites to stubs ([pacga.md](pacga.md)); for A/B measurements |
| `--scratch DIR` | Separate directory for this run's shared arena, allowing a guest run beside a booted system on the same root |
| `--gpu SOCKET`, `--gpu-not PROG`, `--gpu-record FILE` | Hardware rendering ([gpu/README.md](../gpu/README.md)): GPU host socket; programs excluded from GPU; replay device answers from a record with no host |
| `--refresh HZ` | Panel refresh rate (default `60`): sets Core Animation's display beat for the boot, read from the argument once at startup. The Android app also requests that rate for its window and panel layer, and it moves those requests with battery saver while the guest runs (60 Hz with saver on, back to the guest's own rate with saver off). The guest's own beat stays at the boot value until reboot, which is the capped peak whether saver was on at boot or not. While saver is on the guest may pace above the 60 Hz panel until saver turns off |
| `--adaptive-phase` | Experimental hardware rendering on Android 13+. Use Android frame deadlines and buffer readiness to adjust the phase reported to Core Animation. Requires a matching app and GPU host. Falls back to measured latch timing without usable feedback. A fixed `--glass-lead US` or `--no-frame-pace` disables it. With `--log frames`, compare `frame phase:` slack and coverage with `frame info:` lead and measured latch lead. |
| `--glass-lead US` | Experiments with the phase of Core Animation's beat under hardware rendering. The display's frame info tells iOS when each swap reached the glass, less the lead Android's compositor took the frame by (measured per frame, about 10 ms on a 60 Hz panel), so the beat falls where the compositor takes a frame and a frame has a whole refresh to make the next one. This option takes a fixed lead in microseconds off instead (`0`: the beat falls on the panel's refresh itself). `--log frames` prints each report (`frame info: swap N on the glass ...`) |
| `--no-frame-pace` | Under hardware rendering, shows every picture as soon as it can be instead of keeping each to the refresh its swap asked for ([gpu/README.md](../gpu/README.md), "Frame timing"): for comparing the two. `--log frames` prints what the pace did with each swap (`frame pace: swap N asks for the refresh ...`) |

## Panel link & audio link (`tools/panel.py`)

**Panel link (port `27042`):** served by `backboardd` once it starts (roughly 20 seconds
into a boot; connecting earlier hangs waiting for the listener). Serves multiple clients at
once. A system booted from the shell (`scripts/boot.sh`) serves it on TCP. The app's system
serves it only on its private socket (`files/panel.sock`), which `adb forward` cannot
reach; for `tools/panel.py` add `--panel-port 27042` to `files/ikernel.args` (one option
per line) and restart iOS, which opens TCP as well.

```sh
adb forward tcp:27042 tcp:27042
tools/panel.py swipe 0.5 0.995 0.5 0.3 shot home.png
```

Use `scripts/panel.sh` when targeting a second device via `ANDROID_SERIAL` on a separate
local port (`PANEL_PORT`, default `27142`).

**Audio link (port `27043`):** streams 16-bit stereo 48 kHz PCM from `/dev/idroid-audio`
whenever iOS plays sound, on the port after the panel link's (the app's system: on
`files/audio.sock`, and on TCP with `--panel-port` as above):

```sh
adb forward tcp:27043 tcp:27043
tools/panel.py listen out.wav 10
```

## Data volume & shared cache updates

### Data volume (`scripts/prepare-data.sh`)

Run automatically by `run.sh`, `boot.sh`, and `demo.sh`, `scripts/prepare-data.sh` invokes
`fwprep data` on the device to create or update the Data volume's restore leftovers
(directories, persona manifest, finished Setup Assistant, disabled missing-hardware daemons,
and the sparse APFS image at `/dev/disk0s1` formatted by the firmware's `newfs_apfs`).

By default `fwprep data` disables the lock screen via SpringBoard's `SBDontLockEver` managed
preference. Set `IDROID_LOCKSCREEN=1` in the environment to keep the lock screen enabled.
In both modes `SBDisallowGlassTime` keeps the clock readable in Notification Centre and on
the lock screen by using SpringBoard's plain digits.

### Shared cache patches (`tools/fwprep/cache.go`)

`tools/fwprep` is the single source of truth for firmware preparation on both the app and
host scripts. To add a new patch to the shared cache:

1. Add the patch entry to `codePatches` in `tools/fwprep/cache.go`.
2. Apply it incrementally to an already-prepared cache without re-unpacking the firmware:
   ```sh
   scripts/build-fwprep.sh host
   build/host/fwprep cache -patch-only work/cache/24B156
   ```
   On a device, point `-patch-only` at
   `root/private/preboot/Cryptexes/OS/System/Library/Caches/com.apple.dyld`.

## Profiling helpers

- `scripts/guest-ps.sh` — runs on device; lists live guest processes with host PID, name,
  CPU ticks, and thread count.
- `scripts/sample-guest.sh NAME [TICKS] [WAIT_SECONDS]` — runs on device (requires root /
  `su 0`); waits until guest process `NAME` exceeds `TICKS`, then captures a 3-second
  `simpleperf` CPU call-graph profile.

## Things that cost time (debugging pitfalls)

- **Toybox `grep` on Android:** `a\|b` silently matches nothing without error. Use
  `grep -E 'a|b'` (and `-a` on binary/mixed logs), or pull the log and search on macOS.
- **Guest backtraces via `kill -30`:** `adb shell kill -30 PID` (using the *host* PID of a
  guest process) dumps every guest thread's PC and stack frames to the log; resolve them
  with `scripts/sym.sh`. Note that it freezes the process for several seconds.
- **Guest `stderr` and `os_log`:** reach the log only when `--log trap` is enabled for the
  programs listed in `--only` (add `--guest-env OS_ACTIVITY_DT_MODE=1` for `os_log`).
- **`run.sh` vs booted system:** under `IDROID_TARGET=shell`, `scripts/run.sh` kills any
  booted `shell` system because both share the same arena directory. Running beside a booted
  system requires `--scratch` (handled automatically by `IDROID_TARGET=app scripts/run.sh`
  and `scripts/test-gpu.sh`).
- **Slow `/proc` walks as the app user:** scanning all of `/proc` takes ~8 seconds on a
  phone because every other user's directory is refused individually. Always filter first
  with `ps -o pid= -u $(id -u)`.
- **Slow boots:** a slow boot is usually waiting on a daemon that hangs or crash-loops, not
  doing useful work. Check which processes keep restarting and look for watchdogs firing at
  10, 60, 240, and 300 seconds.
- **First boot of a new Data volume:** runs iOS migration for 49 system apps and takes
  several minutes. On the Android emulator it takes ~3× longer if the app window stays in
  front, because every frame of the progress bar crosses the panel link.
- **`launchd` job cache:** this firmware's `launchd` loads jobs **only** from
  `/System/Library/xpc/launchd.plist`. A plist dropped into `LaunchDaemons` is ignored. To
  add a permanent iDroid daemon, use `fwprep job`; to inject a temporary job for one test
  boot, see `scripts/test-audio.sh`.
- **Launch daemons of packages (experimental):** with the Sileo setting on, the app runs
  `fwprep job -packages`, which copies the jobs packages have put in
  `/var/jb/Library/LaunchDaemons/*.plist` into that cache (`tools/fwprep/pkgjobs.go`), under
  keys in `/System/Library/LaunchDaemons/`: launchd starts no job whose key is elsewhere. A
  job starts at the boot after its package is installed (there is no `launchctl load`) and
  runs as root unless it names a user. One that takes the label or a Mach service of
  another job in the cache, or has no label or program, is left out; `files/fwprep-job.log`
  names each job taken and each left out, with the reason. With the setting off, and in a
  safe boot, none of them is in the cache.
- **IOKit services of packages (experimental):** a package can publish an IOKit service
  that its own daemon answers. Its manifest, a property list in
  `/var/jb/Library/idroid/IOKitServices/`, names the class (`IOClass`), the Unix socket under
  `/var/jb` the daemon listens on (`Socket`) and, if wanted, `IOUserClientClass` and other
  `Properties` (`tools/fwprep/iokitsvc.go`). The same `fwprep job -packages` makes of the
  manifests `/System/Library/Caches/idroid/package-services.bin`, and `ikernel --sileo` adds
  the services under `IOResources` and passes what a client asks of one (open, methods with
  scalars and structures, close) to the daemon; `kernel/iokit_package.h` has what crosses the
  socket. Not passed on: asynchronous methods, notifications, mapped memory, traps. A class
  the system already has is left out, and a daemon that is not there or does not answer in
  ten seconds gives the client an error. `files/fwprep-job.log` names each service taken
  and each left out. A manifest may also list, under `LaunchDaemons`, labels of the
  firmware's jobs that `fwprep` disables for want of the service (`launchdDisabledLabels`
  in `tools/fwprep/launchd.go`): with the service they are in launchd's cache again, started
  on demand, and no other job can be named. Such a daemon was disabled because its clients
  wait on it without end when what it needs is missing, so a service that does not answer
  it brings that back.
- **Tweaks in daemons (experimental):** with tweak injection on, `ikernel` loads the
  injector into SpringBoard and the apps, and into the daemons a tweak's filter names
  under `Executables`. The same `fwprep job -packages` lists those names in
  `/System/Library/Caches/idroid/tweak-daemons`, which `ikernel` reads when it starts, so
  a tweak installed later reaches a daemon at the next boot. Never `launchd` or iDroid's own
  daemons. A daemon that crashes three times with tweaks starts without them until the next
  boot (`ikernel.log` says so).
- **Unsigned guest binaries:** `dyld` refuses unsigned code in the root; an ad hoc signature
  (`codesign -s -`) is enough.
