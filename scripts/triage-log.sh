#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Sorts what ended or troubled guest processes in an ikernel.log by kind, most frequent first,
# so a boot's crashes are read as a table instead of a scroll:
#   scripts/triage-log.sh ikernel.log
# Kinds: guest crashes (a fault or a breakpoint: the guest's own code), aborts with a reason
# (the guest gave up and said why), library messages (uncaught exceptions, libc's abort text),
# host signal observations (the sender is unknown), faults that were only reported
# (os_fault_with_payload: often the cause of a crash that follows), and - for a screen that
# stays empty or frozen without any crash - the display and GPU's own lines, memory pressure
# (jetsam), and the links that did not come up.
set -e
L="${1:?usage: scripts/triage-log.sh ikernel.log}"
[ -f "$L" ] && [ -r "$L" ] || { echo "cannot read log: $L" >&2; exit 1; }
export LC_ALL=C
section() { printf '\n== %s\n' "$1"; }
count() { sort | uniq -c | sort -rn | head -n "${1:-30}"; }

section "guest crashes (program, signal, pc)"
grep -aE '^ikernel: guest .* pid [0-9]+\): signal .* pc ' "$L" |
  sed -E 's/^ikernel: guest (fault|breakpoint \(brk\)|illegal instruction) \((.*) pid [0-9]+\): (signal [0-9]+) code -?[0-9]+ pc (0x[0-9a-f]+|0).*/\2  \3  pc \4/' | count

section "aborts with a reason (program, reason)"
grep -aE '^ikernel: abort_with_payload' "$L" |
  sed -E 's/^ikernel: abort_with_payload \(pid [0-9]+ (.*)\) (namespace [0-9]+ code [^:]+: )/\1  \2/' | count

section "library messages (uncaught exceptions, abort text)"
grep -aE "^  [A-Za-z0-9_.+-]+'s message: " "$L" | sed -E 's/^  //' | count 20

section "host signal 9 (sender unknown)"
grep -aE 'ended without notice: host signal 9$' "$L" |
  sed -E 's/^ikernel: pid [0-9]+ \((.*), host [0-9]+\) ended without notice: (host signal [0-9]+)$/\1  \2/' | count

section "other host signal observations"
grep -aE 'ended without notice: host signal' "$L" | grep -avE 'host signal 9$' |
  sed -E 's/^ikernel: pid [0-9]+ \((.*), host [0-9]+\) ended without notice: (host signal [0-9]+)$/\1  \2/' | count

section "host exits without notice (program, exit status)"
sed -nE 's/^ikernel: pid [0-9]+ \((.*), host [0-9]+\) ended without notice: (exit status [0-9]+)$/\1  \2/p' "$L" | count

section "faults only reported (os_fault_with_payload)"
grep -aE '^ikernel: os_fault_with_payload' "$L" | sed -E 's/^ikernel: os_fault_with_payload //' | count 15

section "display and GPU (empty or frozen screen, no crash)"
# A white or black screen often ends nothing: the window server falls back to the CPU,
# the GPU's host is missing, or an app is shed before it draws. These are its lines.
grep -aE '^ikernel: .*the window server stays on the CPU$' "$L" |
  sed -E 's/^ikernel: //' | count 10
grep -aE "^ikernel: --gpu .*(no host there|the host gave no device|not a socket)" "$L" |
  sed -E 's/^ikernel: //' | count 10
grep -aE "^ikernel: the GPU's host at .* is gone" "$L" |
  sed -E 's/^ikernel: //' | count 5
grep -aE "^ikernel: no thread for the display's swaps" "$L" |
  sed -E 's/^ikernel: //' | count 5
grep -aE "^ikernel: IOSurface .*no surface RAM here" "$L" |
  sed -E 's/^ikernel: //' | count 5

# Older logs have no outcome; current logs also report requests that were refused.
reboot='^ikernel: reboot\([^)]*\)( from pid [0-9]+: (restart|shut down))?$'
section "memory pressure (jetsam) and reboots"
grep -aE '^ikernel: jetsam: pid ' "$L" | sed -E 's/^ikernel: jetsam: //' | count 10
grep -aE "$reboot" "$L" | sed -E 's/^ikernel: //' | count 5

section "firmware and links that did not come up"
grep -aE '^ikernel: cannot load .*: errno [0-9]+$' "$L" | sed -E 's/^ikernel: //' | count 10
grep -aE '^ikernel: (no IOKit registry at|out of memory entries|fatal:)' "$L" |
  sed -E 's/^ikernel: //' | count 10
grep -aE '^ikernel: (panel|audio|volume|torch|battery|wifi) link: ' "$L" |
  sed -E 's/^ikernel: //' | count 10

section "totals"
printf 'crashes %s  aborts %s  host SIGKILL reports %s  reported faults %s\n' \
  "$(grep -acE '^ikernel: guest .* pid [0-9]+\): signal .* pc ' "$L" || true)" \
  "$(grep -acE '^ikernel: abort_with_payload' "$L" || true)" \
  "$(grep -acE 'ended without notice: host signal 9$' "$L" || true)" \
  "$(grep -acE '^ikernel: os_fault_with_payload' "$L" || true)"
printf 'CPU-only window server %s  jetsam %s  reboots %s\n' \
  "$(grep -acE '^ikernel: .*the window server stays on the CPU$' "$L" || true)" \
  "$(grep -acE '^ikernel: jetsam: pid ' "$L" || true)" \
  "$(grep -acE "$reboot" "$L" || true)"
