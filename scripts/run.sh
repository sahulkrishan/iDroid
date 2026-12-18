#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Pushes ikernel and the guest test programs to the device and runs one:
#   scripts/run.sh [--log trap,missing] /usr/local/bin/hello [args...]
# ANDROID_SERIAL selects the device (default: the emulator), IDROID_TARGET whose firmware
# (scripts/device.sh):
#   shell (default)  the root in /data/local/tmp/idroid. Ends the system booted there first:
#                    the two would share their kernel memory's files.
#   app              the app's, as the app's user. This build's ikernel runs from the app's
#                    files/dev with a scratch directory of its own there, beside the app's
#                    system, which goes on (the package's ikernel is not used: a change needs
#                    no new package to be tried). The app has to have its firmware
#                    (scripts/demo.sh).
#   local            no device: this machine (arm64 Linux), the root in work/local/root (or
#                    IDROID_LOCAL_DIR's). build/android/ikernel and build/guest are run as
#                    they are, so they may come from another machine's build. Ends what an
#                    earlier run left there first. No panel is listened for.
# IDROID_PREPARE controls staging (putting ikernel and build/guest in place and running
# scripts/prepare-data.sh):
#   (unset)          stage, then run ikernel
#   only             stage and exit without starting ikernel
#   skip             assume staging has already run; only stop leftover guests and run ikernel
set -e
cd "$(dirname "$0")/.."
. scripts/device.sh
# HID queue tests need a real panel. Give each its own kernel, scratch and loopback port
# on every target; never stop another system or prepare its Data volume for this test.
case " $* " in
  *' /usr/local/bin/hidkeyboard '*|*' /usr/local/bin/hidmouse '*|*' /usr/local/bin/hidgamepad '*)
    case " $* " in
      *' --panel-port '*|*' --scratch '*) echo 'HID tests supply their own panel and scratch' >&2; exit 1 ;;
      *' /usr/local/bin/hidmouse '*) testname=hidmouse ;;
      *' /usr/local/bin/hidgamepad '*) testname=hidgamepad ;;
      *) testname=hidkeyboard ;;
    esac
    run=$DEV/run-$testname
    port=$((40000 + $$ % 20000))
    dsh "test -e '$D/root/sbin/launchd' && mkdir -p '$run' '$D/root/usr/local/bin'"
    dput build/android/ikernel "$run/ikernel"
    dput "build/guest/$testname" "$D/root/usr/local/bin/$testname"
    dsh "IDROID_PANEL_BIND=127.0.0.1 '$run/ikernel' --root '$D/root' --scratch '$run' --panel-port $port $* $port"
    exit ;;
esac
if [ "${IDROID_TARGET:-shell}" = app ]; then
  if [ "${IDROID_PREPARE:-}" != skip ]; then
    dsh "[ -e $D/root/sbin/launchd ]" || { echo "the app has no firmware on $ANDROID_SERIAL (scripts/demo.sh)" >&2; exit 1; }
    dstop $DEV/ikernel  # what an earlier run left running
    dsh "mkdir -p $DEV/run $D/root/usr/local/bin"
    dput build/android/ikernel $DEV/ikernel
    (cd build/guest && COPYFILE_DISABLE=1 tar cf - --exclude '*.dSYM' .) | adb exec-in $AS tar xf - -C $D/root/usr/local/bin
    if [ "${IDROID_PREPARE:-}" = only ]; then exit 0; fi
  else
    dstop $DEV/ikernel  # what an earlier run left running
  fi
  adb shell "$AS $DEV/ikernel --root $D/root --scratch $DEV/run --panel-port 0 $*"
  exit
fi
if [ "${IDROID_TARGET:-shell}" = local ]; then
  if [ "${IDROID_PREPARE:-}" != skip ]; then
    [ -e "$D/root/sbin/launchd" ] || { echo "no firmware in $D/root (fwprep install -root $D/root)" >&2; exit 1; }
    dkill
    dput build/android/ikernel "$IK"
    mkdir -p "$D/root/usr/local/bin"
    for f in build/guest/*; do
      case "$f" in *.dSYM) continue;; esac
      [ -f "$f" ] && cp "$f" "$D/root/usr/local/bin/"
    done
    scripts/prepare-data.sh >/dev/null
    if [ "${IDROID_PREPARE:-}" = only ]; then exit 0; fi
  else
    dkill
  fi
  exec "$IK" --root "$D/root" --panel-port 0 "$@"
fi
if [ "${IDROID_PREPARE:-}" != skip ]; then
  adb push -q scripts/kill-guests.sh $D/kill-guests.sh >/dev/null
  adb shell "sh $D/kill-guests.sh" || true
  adb push -q build/android/ikernel $D/ikernel >/dev/null
  for f in build/guest/*; do
    case "$f" in *.dSYM) continue;; esac
    adb push -q "$f" $D/root/usr/local/bin/ >/dev/null
  done
  scripts/prepare-data.sh >/dev/null
  if [ "${IDROID_PREPARE:-}" = only ]; then exit 0; fi
else
  adb shell "sh $D/kill-guests.sh" || true
fi
adb shell "$D/ikernel --root $D/root $*"
