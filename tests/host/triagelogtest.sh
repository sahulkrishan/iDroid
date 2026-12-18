#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Host test of scripts/triage-log.sh: a log that shows nothing on screen must still be
# triaged (display and GPU, memory pressure, links that did not come up), an empty log is
# no error, and a section with no match does not end the script (set -e).
#   scripts/test-host.sh   (or: sh tests/host/triagelogtest.sh)
set -eu
cd "$(dirname "$0")/../.."
TRIAGE=scripts/triage-log.sh
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT INT TERM
fail=0
ok() { printf 'ok   %s\n' "$1"; }
bad() { printf 'FAIL %s\n' "$1"; fail=1; }

cat >"$tmp/sample.log" <<'SAMPLE'
ikernel: guest fault (/x/Foo pid 12): signal 11 code 1 pc 0x1234 lr 0x1000 sp 0x2000 fault 0x0
ikernel: guest fault (/x/NullJump pid 13): signal 11 code 1 pc 0 lr 0x1000 sp 0x2000 fault 0
  libsystem_c.dylib's message: abort() called
ikernel: abort_with_payload (pid 3 /x/bar) namespace 2 code 0x1: a reason
ikernel: pid 9 (/x/baz, host 99) ended without notice: host signal 9
ikernel: pid 10 (/x/other, host 100) ended without notice: host signal 15
ikernel: pid 441 (/Applications/Fixture.app/Fixture, host 1500) ended without notice: exit status 78
ikernel: backboardd: the window server stays on the CPU
ikernel: --gpu /data/x: no host there
ikernel: --gpu /data/y: the host gave no device
ikernel: --gpu /data/z: not a socket
ikernel: the GPU's host at /data/g is gone
ikernel: no thread for the display's swaps
ikernel: IOSurface 3: no surface RAM here for its 4096 bytes at 0x0
ikernel: jetsam: pid 44 (Foo) shed at memory level 2
ikernel: jetsam: pid 45 (Bar) shed at memory level 1
ikernel: reboot(0x1)
ikernel: reboot(0x8) from pid 42: refused
ikernel: reboot(0) from pid 1: restart
ikernel: reboot(0x8) from pid 1: shut down
ikernel: cannot load /usr/lib/foo: errno 2
ikernel: no IOKit registry at /x
ikernel: fatal: something broke
ikernel: panel link: gone
ikernel: wifi link: no initial reading
ikernel: os_fault_with_payload (pid 7): fault 1
SAMPLE
: >"$tmp/empty.log"
printf 'ikernel: --gpu /data/x: no host there\n' >"$tmp/gpu-only.log"

# Lines under a section's header, up to the next one.
section_lines() {
  awk -v h="== $1" '$0 == h { on = 1; next } on && /^== / { on = 0 } on && NF { n++ } END { print n + 0 }' "$2"
}

if "$TRIAGE" "$tmp/sample.log" >"$tmp/sample.out" 2>&1; then
  ok "sample log: exits 0"
else
  bad "sample log: should exit 0"
fi
for s in "display and GPU (empty or frozen screen, no crash)" "memory pressure (jetsam) and reboots" "firmware and links that did not come up"; do
  grep -qF "== $s" "$tmp/sample.out" && ok "sample log: section '$s'" || bad "sample log: no section '$s'"
done
[ "$(section_lines 'display and GPU (empty or frozen screen, no crash)' "$tmp/sample.out")" = 7 ] &&
  ok "sample log: 7 display/GPU lines" || bad "sample log: display/GPU lines"
[ "$(section_lines 'memory pressure (jetsam) and reboots' "$tmp/sample.out")" = 5 ] &&
  ok "sample log: 5 memory lines" || bad "sample log: memory lines"
[ "$(section_lines 'firmware and links that did not come up' "$tmp/sample.out")" = 5 ] &&
  ok "sample log: 5 firmware/link lines" || bad "sample log: firmware/link lines"
for outcome in '/x/baz  host signal 9' '/x/other  host signal 15' '/Applications/Fixture.app/Fixture  exit status 78'; do
  grep -qF "$outcome" "$tmp/sample.out" && ok "sample log: $outcome" || bad "sample log: missing $outcome"
done
grep -qF 'wifi link: no initial reading' "$tmp/sample.out" &&
  ok "sample log: includes wifi link line" || bad "sample log: wifi link line"
grep -qF 'crashes 2  aborts 1  host SIGKILL reports 1  reported faults 1' "$tmp/sample.out" &&
  ok "sample log: crash totals" || bad "sample log: crash totals"
grep -qF 'CPU-only window server 1  jetsam 2  reboots 3' "$tmp/sample.out" &&
  ok "sample log: display/memory totals" || bad "sample log: display/memory totals"

if "$TRIAGE" "$tmp/empty.log" >"$tmp/empty.out" 2>&1; then
  ok "empty log: exits 0"
else
  bad "empty log: should exit 0"
fi
grep -qF 'crashes 0  aborts 0  host SIGKILL reports 0  reported faults 0' "$tmp/empty.out" &&
  ok "empty log: zero totals" || bad "empty log: zero totals"
grep -qF 'CPU-only window server 0  jetsam 0  reboots 0' "$tmp/empty.out" &&
  ok "empty log: zero display/memory totals" || bad "empty log: zero display/memory totals"

# A section whose greps match nothing must not end the script under set -e.
if "$TRIAGE" "$tmp/gpu-only.log" >"$tmp/gpu-only.out" 2>&1; then
  ok "one-line log: exits 0"
else
  bad "one-line log: should exit 0"
fi
[ "$(section_lines 'display and GPU (empty or frozen screen, no crash)' "$tmp/gpu-only.out")" = 1 ] &&
  ok "one-line log: 1 display/GPU line" || bad "one-line log: display/GPU line"

[ $fail -eq 0 ] || exit 1
echo "triagelogtest: all ok"
