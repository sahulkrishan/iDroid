#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later

# Install an unencrypted .ipa from the host PC into iDroid's inbox on a connected Android device.
# Usage: scripts/install-ipa.sh [--serial SERIAL] [--app-group ID] <path/to/app.ipa>
set -euo pipefail

usage() {
  cat <<'EOF'
Usage: scripts/install-ipa.sh [--serial SERIAL] [--app-group ID] <path/to/app.ipa>

Unpacks Payload/ from an unencrypted .ipa on the PC and installs it into
iDroid's inbox on the connected Android device (requires root `su` or debuggable `run-as`).
The app icon appears on the iOS Home Screen automatically once idroid-installd processes it.

--app-group ID   Sign an unsigned app and its extensions with group.<app bundle ID>.
                 Requires a host C compiler. The original IPA is unchanged.

Environment:
  ANDROID_SERIAL   Target adb device serial (default: auto-detect USB device)
EOF
}

SERIAL="${ANDROID_SERIAL:-}"
IPA=""
APP_GROUP=""

while [ "$#" -gt 0 ]; do
  case "$1" in
    --app-group)
      [ "$#" -ge 2 ] && [ -n "$2" ] || { echo "error: --app-group requires an ID" >&2; exit 2; }
      APP_GROUP="$2"
      shift 2
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    -s|--serial)
      [ "$#" -ge 2 ] || { echo "error: --serial requires an argument" >&2; exit 2; }
      SERIAL="$2"
      shift 2
      ;;
    -*)
      echo "error: unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
    *)
      [ -z "$IPA" ] || { echo "error: unexpected extra argument: $1" >&2; exit 2; }
      IPA="$1"
      shift
      ;;
  esac
done

[ -n "$IPA" ] || { usage >&2; exit 2; }
[ -f "$IPA" ] || { echo "error: file not found: $IPA" >&2; exit 1; }

command -v adb >/dev/null 2>&1 || {
  echo "error: adb is not on PATH: install Android platform-tools" >&2
  echo "       (or, with the .ipa already on the phone, share it to iDroid instead)" >&2
  exit 1
}

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
APP_NAME="$(python3 "$(dirname "$0")/ipa-preflight.py" "$IPA" --extract "$TMP")"

if [ -z "$SERIAL" ]; then
  # Prefer USB-connected device, falling back to first ready device.
  SERIAL="$(adb devices -l | awk 'NR>1 && $2=="device" && /usb:/ {print $1; exit}')"
  if [ -z "$SERIAL" ]; then
    SERIAL="$(adb devices -l | awk 'NR>1 && $2=="device" {print $1; exit}')"
  fi
fi
[ -n "$SERIAL" ] || { echo "error: no connected adb device found" >&2; exit 1; }

if [ -n "$APP_GROUP" ]; then
  # Keep the compiler output separate from all paths supplied by the archive.
  SIGN_DIR="$(mktemp -d)"
  trap 'rm -rf "$TMP" "$SIGN_DIR"' EXIT
  "${CC:-cc}" -O2 "$(dirname "$0")/sign-app-group.c" -o "$SIGN_DIR/sign-app-group"
  python3 - "$TMP" "$APP_GROUP" "$SIGN_DIR/sign-app-group" <<'PY'
import pathlib
import plistlib
import re
import subprocess
import sys
from xml.parsers.expat import ExpatError

root = pathlib.Path(sys.argv[1])
group = sys.argv[2]
apps = list((root / "Payload").glob("*.app"))
if len(apps) != 1:
    sys.exit("error: expected exactly one app")
app = apps[0]
plugins = app / "PlugIns"
if plugins.is_symlink():
    sys.exit("error: invalid PlugIns directory")
for bundle in [app, *plugins.glob("*.appex")]:
    plist = bundle / "Info.plist"
    if bundle.is_symlink() or plist.is_symlink():
        sys.exit("error: invalid app or extension bundle")
    try:
        info = plistlib.loads(plist.read_bytes())
    except (OSError, ValueError, plistlib.InvalidFileException, ExpatError) as error:
        sys.exit(f"error: cannot read {plist}: {error}")
    if not isinstance(info, dict):
        sys.exit(f"error: invalid Info.plist in {bundle.name}")
    identifier = info.get("CFBundleIdentifier")
    name = info.get("CFBundleExecutable")
    if not isinstance(identifier, str) or not re.fullmatch(r"[A-Za-z0-9.-]+", identifier):
        sys.exit("error: invalid bundle ID")
    if not isinstance(name, str) or not name or "/" in name or name in (".", ".."):
        sys.exit("error: invalid executable name")
    if bundle == app:
        parent = identifier
        if group != "group." + parent:
            sys.exit("error: expected group." + parent)
    elif not identifier.startswith(parent + "."):
        sys.exit("error: unrelated extension " + identifier)
    if subprocess.call([sys.argv[3], bundle / name, identifier, group]):
        sys.exit(1)
PY
fi

ENTRY="$(date +%Y%m%d-%H%M%S)-$$"

echo "Installing $APP_NAME to $SERIAL (inbox entry $ENTRY)..."

# Stream Payload/ into the selected guest's inbox under <entry>.part,
# fix ownership when running as root, rename atomically, and wake idroid-installd.
run_remote() {
  local mode="$1" files="$2"
  local chown_inbox="" chown_part=""
  if [ "$mode" = su ]; then
    chown_inbox='OWNER=$(stat -c %u:%g "$FILES"); chown "$OWNER" "$INBOX"; '
    chown_part='chown -R "$OWNER" "$PART"; '
  fi

  local script b64
  script="set -e; FILES=$files; HOME_DIR=\"\$FILES\"; if [ -f \"\$FILES/device\" ] && [ \"\$(tr -d '\\r\\n ' < \"\$FILES/device\")\" = iPad14,1 ]; then HOME_DIR=\"\$FILES/pad\"; fi; [ -d \"\$HOME_DIR/root\" ] || { echo error: iDroid root is not initialized yet >&2; exit 1; }; INBOX=\"\$HOME_DIR/root/private/var/mobile/Media/iDroidInbox\"; mkdir -p \"\$INBOX\"; ${chown_inbox}PART=\"\$INBOX/$ENTRY.part\"; trap 'rm -rf \"\$PART\"' EXIT; mkdir -p \"\$PART\"; tar -C \"\$PART\" -xf -; ${chown_part}mv \"\$PART\" \"\$INBOX/$ENTRY\"; trap - EXIT; if [ -p \"\$INBOX/.wake\" ]; then timeout 1 sh -c 'printf x > \"\$1\"' _ \"\$INBOX/.wake\" 2>/dev/null || true; fi"
  b64="$(printf '%s' "$script" | base64 | tr -d '\r\n')"

  # macOS's tar stores each file's extended attributes (the com.apple.provenance an unzipped
  # file gets) as an AppleDouble ._NAME beside it; the phone's tar unpacks those as files,
  # and Payload/._NAME.app makes idroid-installd see two apps. COPYFILE_DISABLE leaves them out.
  if [ "$mode" = su ]; then
    COPYFILE_DISABLE=1 tar -C "$TMP" -cf - Payload | adb -s "$SERIAL" shell "su -c \"eval \\\"\\\$(echo $b64 | base64 -d)\\\"\""
  else
    COPYFILE_DISABLE=1 tar -C "$TMP" -cf - Payload | adb -s "$SERIAL" shell "run-as dev.idroid.panel sh -c 'eval \"\$(echo $b64 | base64 -d)\"'"
  fi
}

if adb -s "$SERIAL" shell "su -c true" >/dev/null 2>&1; then
  run_remote su /data/data/dev.idroid.panel/files
elif adb -s "$SERIAL" shell "run-as dev.idroid.panel true" >/dev/null 2>&1; then
  run_remote run-as files
else
  echo "error: neither root (su) nor debuggable app (run-as dev.idroid.panel) is available on $SERIAL" >&2
  exit 1
fi

echo "Done! $APP_NAME queued in iDroidInbox ($ENTRY)."
echo "If iOS is running, it will appear on the Home Screen shortly; otherwise on next boot."
