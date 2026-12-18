#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later

# Development boot with hardware rendering: iOS from /data/local/tmp/idroid as adb's shell
# user, as scripts/boot.sh boots it, with the GPU's host (gpu-host, build/gpu) beside it.
#   scripts/boot-gpu.sh [ikernel options]       the system with --gpu on gpu-host's socket
#   scripts/boot-gpu.sh --sw [ikernel options]  the same boot with no GPU (software rendering)
#   scripts/boot-gpu.sh stop
# The device (ANDROID_SERIAL) is set up as for scripts/boot.sh: the root file system, the
# registry, the Data volume and the speaker's driver are what that script left there.
# Logs on the device: /data/local/tmp/idroid/boot.log, /data/local/tmp/idroid-gpu/host.log.
# The screen: the app, in front (its package carries the relay the frames go through), or
# scripts/panel.sh.
#   HOST_FLAGS  gpu-host's options (-v; --trace for a line per command buffer)
#   HOST_ENV    variables for gpu-host (REIMS_VGPU_LOG=…)     IKERNEL_ENV  for ikernel
#   REFRESH     the panel's refresh rate (the screen's fastest)
#   DISPLAY_LINK=0  frames over the panel link alone
set -eu
. "$(dirname "$0")/../gpu/env.sh"
: "${ANDROID_SERIAL:?the device to boot on}"
D=/data/local/tmp/idroid
M=$GPU_DEV
B=$D/root/System/Library/Extensions/reims-graphics.bundle
SOCKET=${GPU_SOCKET:-@idroid-gpu}
TMP=$GPU_OUT/tmp
mkdir -p "$TMP"
adb shell "mkdir -p $M/bin $M/lib $M/tmp"
# Guests go at once by their command line; the device's own script (a pass over every thread
# of every process, over a minute) only where that leaves one.
# (From a file: on the shell's own command line the pattern would match the shell.)
printf "pkill -9 -f 'ikernel --root'\nsleep 1\npkill -9 -f 'ikernel --root'\nsleep 1\npgrep -f 'ikernel --root' > /dev/null && sh $D/kill-guests.sh\ntrue\n" > "$TMP/kill-fast.sh"
adb push -q "$TMP/kill-fast.sh" $M/kill-fast.sh
adb push -q "$REPO/scripts/kill-guests.sh" $D/kill-guests.sh
# The host takes SIGTERM as a quiesce, writing its pipeline cache (up to 2.5 s): a new one waits
# for it to end, as it still holds the socket, and kills it past 3 s; then waits for that too (up
# to 2 s more: a thread in a driver's call can hold it), keeping host.pid where it is still there.
# Only a process of host.pid that is still a gpu-host (its command line): one that ended may have
# left its PID to another.
adb shell "sh $M/kill-fast.sh; host() { grep -q gpu-host /proc/\$1/cmdline 2>/dev/null; }; \
  if [ -f $M/host.pid ]; then p=\$(cat $M/host.pid); \
  if host \$p; then kill \$p 2>/dev/null; \
  i=0; while host \$p && [ \$i -lt 30 ]; do sleep 0.1; i=\$((i+1)); done; \
  host \$p && kill -9 \$p 2>/dev/null; \
  i=0; while host \$p && [ \$i -lt 20 ]; do sleep 0.1; i=\$((i+1)); done; \
  if host \$p; then echo \"the old host (\$p) did not end\"; exit 1; fi; fi; fi; \
  rm -f $M/host.pid" || exit 1
[ "${1:-}" = stop ] && exit 0
# Core Animation without its offline pipeline manifest: one of its pipelines reads the alpha
# plane of the framebuffer it draws into, which metal2vulkan refuses on this GPU (no
# VK_EXT_attachment_feedback_loop_layout), and a pipeline that fails there aborts backboardd.
# And without compressed images kept as their GPU stores them: an iOS device makes a texture
# over such bytes (newTextureWithBytesNoCopy:length:descriptor:deallocator:), this one cannot.
# And no GPU for cameracaptured: it compiles some 470 video pipelines as it starts, and a few of
# them end Adreno's shader compiler (a null pointer in libllvm-qgl), in the host's process.
# And SwiftUI's RenderBox on the CPU: its shaders read the attachment they draw into (framebuffer
# fetch), refused the same way, and what it then draws is black (widgets, rounded corners).
# And Core Animation's blurs and backdrops as render passes, not as compute kernels: the
# kernels keep their tile in an imageblock, which Vulkan has none of, so metal2vulkan gives each
# 32 by 32 threadgroup memory and barriers for it, and on Adreno one such pass over the screen
# takes 4.5 ms. A fling past the Home Screen's last page blurs the screen several times a frame:
# one frame in seven took over 16 ms, one in twenty with the render passes, the same picture;
# disabling backdrop compute similarly avoids heavy compute dispatch bursts on mobile GPUs.
# Its variable blurs (under the Dock, App Library and Control Center) the same way: their copy
# of the base mip and their downsample are kernels with 32 by 32 and 16 by 32 tiles in an
# imageblock, and on a Mali-G715 (Pixel 9) one such pass took 9 to 16 ms. Paging the Home
# Screen into App Library and opening Control Center gave the compositor 194 and 198 command
# buffers over 16.7 ms in two runs, all but one of them with such a kernel; 33 and 31 with the
# render passes, the same picture.
GPU="--gpu $SOCKET --gpu-not cameracaptured --system-env CA_DISABLE_PRECOMPILED_PIPELINES=1 --system-env CA_DISABLE_COMPRESSED_CG_IMAGES=1 --system-env RB_DISABLE_GPU=1 --system-env CA_DISABLE_COMPUTE_BLUR=1 --system-env CA_DISABLE_BACKDROP_COMPUTE=1 --system-env CA_DISABLE_COMPUTE_COPY_BASE_MIP=1 --system-env CA_DISABLE_COMPUTE_DOWNSAMPLE_BLUR=1"
# Clamp vibrancy before blending. In the 8-bit framebuffer a light button's
# press highlight can otherwise saturate both the glyph and its background.
GPU="$GPU --system-env CA_VIBRANT_CLAMP_LIMIT=1"
if [ "${1:-}" = --sw ]; then GPU=; shift; fi
# iOS draws as often as this device's screen refreshes at its fastest (REFRESH=60 for the
# rate a phone of this model has): with the GPU, where a frame is cheap enough for it.
if [ -n "$GPU" ]; then
    R=${REFRESH:-$(adb shell dumpsys display 2>/dev/null | grep -a -o 'supportedRefreshRates \[[^]]*' | head -1 |
        tr -c '0-9.\n' ' ' | tr ' ' '\n' | sort -n | tail -1 | cut -d. -f1)}
    [ -n "$R" ] && [ "$R" -gt 60 ] && GPU="$GPU --refresh $R"
fi
# The panel's pictures as the GPU's own buffers (kernel/display_link.h), where the app is
# installed: its package carries the relay this user runs as the app's, found at each start of
# it (an install moves the package). DISPLAY_LINK=0 for the panel link's frames alone.
DLINK=
if [ -n "$GPU" ] && [ "${DISPLAY_LINK:-1}" != 0 ] && adb shell pm path dev.idroid.panel 2>/dev/null | grep -q '^package:'; then
    cat > "$TMP/relay.sh" <<'RELAY'
P=$(pm path dev.idroid.panel | sed -n 's/^package://p' | head -1)
[ -n "$P" ] || exit 4
exec run-as dev.idroid.panel "${P%/base.apk}/lib/arm64/libidroidrelay.so" "$1"
RELAY
    adb push -q "$TMP/relay.sh" $M/relay.sh
    DLINK="--display 'sh $M/relay.sh'"
fi
adb push -q "$REPO/build/android/ikernel" $D/ikernel
if [ -n "$GPU" ]; then
    adb shell "mkdir -p $B/_CodeSignature"
    adb push -q "$GPU_OUT/host/bin/gpu-host" "$GPU_OUT/host/bin/reims-vgpu-compile" $M/bin/
    adb push -q "$GPU_OUT/host/lib/libreims_vgpu.so" $M/lib/
    for f in reims-graphics Info.plist wire-version-3 _CodeSignature/CodeResources; do
        adb push -q "$GPU_OUT/bundle/reims-graphics.bundle/$f" "$B/$f"
    done
    adb shell "cd $M && rm -f host.log && (${HOST_ENV:-} HOME=$M TMPDIR=$M/tmp setsid bin/gpu-host ${HOST_FLAGS--v} $DLINK $SOCKET > host.log 2>&1 < /dev/null & echo \$! > host.pid); \
      i=0; until grep -q 'listening on' host.log 2>/dev/null || [ \$i -ge 100 ]; do sleep 0.1; i=\$((i+1)); done; \
      grep -q 'listening on' host.log || { echo 'the host did not start'; cat host.log; exit 1; }"
fi
adb shell "cd $D && (${IKERNEL_ENV:-} setsid ./ikernel --root root $GPU $* /sbin/launchd > boot.log 2>&1 < /dev/null &)"
echo "booting ${GPU:+with the GPU}"
