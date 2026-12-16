#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds the guest test programs (arm64e, iOS SDK) into build/guest, and the ABI tests for
# the Mac as well (below).
set -e
cd "$(dirname "$0")/.."
mkdir -p build/guest
for src in tests/guest/*.c tests/guest/*.m; do
  [ -f "$src" ] || continue
  name=$(basename "${src%.*}")
  extra=
  case "$name" in
    motionattitude) extra="-framework UIKit -framework CoreMotion -framework CoreLocation" ;;
    surfaceport) extra="-framework CoreFoundation -framework IOSurface" ;;
    postersnapshot) extra="-framework UIKit -framework QuartzCore -framework CoreGraphics" ;;
    metaldev|metalpvrtc) extra="-framework Metal" ;;
    tone|mic_test) extra="-framework AVFAudio" ;;
    surfacetiles) extra="-framework IOSurface" ;;
    atxwrite) extra="-framework CoreGraphics -framework ImageIO -framework IOSurface" ;;
    metaltri|metalsurf|metalblur|metalfetch)
      # Their shaders (metaltri's), compiled here and carried in the binary.
      mkdir -p build/guest-shaders
      xcrun -sdk iphoneos metal -mios-version-min=27.0 -c tests/guest/metaltri.metal -o build/guest-shaders/metaltri.air
      xcrun -sdk iphoneos metallib build/guest-shaders/metaltri.air -o build/guest-shaders/metaltri.metallib
      extra="-framework Metal -framework IOSurface -Wl,-sectcreate,__DATA,__metallib,build/guest-shaders/metaltri.metallib" ;;
  esac
  xcrun -sdk iphoneos clang -arch arm64e -miphoneos-version-min=27.0 -O1 -g \
    -fobjc-arc -framework Foundation -framework IOKit $extra -lsqlite3 "$src" -o "build/guest/$name"
  # csreplace reads its own signature (csops), so it needs one: the iOS link leaves none.
  if [ "$name" = csreplace ]; then codesign -f -s - "build/guest/$name"; fi
done
# location's reader: the same program, entitled to the host's fix (tests/guest/location.c).
cp build/guest/location build/guest/location-reader
codesign -f -s - --entitlements tests/guest/location-reader.entitlements build/guest/location-reader
# The ABI tests (tests/abi), each built twice from the one source: for iOS, as abi-NAME beside
# the others, to run under ikernel; and for this Mac itself (build/abi/xnu), whose XNU says
# what they have to record (scripts/test-abi.sh).
mkdir -p build/abi/xnu
for src in tests/abi/*.c; do
  name=$(basename "${src%.c}")
  xcrun -sdk iphoneos clang -arch arm64e -miphoneos-version-min=27.0 -O1 -g "$src" -o "build/guest/abi-$name"
  xcrun -sdk macosx clang -arch arm64 -O1 -g "$src" -o "build/abi/xnu/$name"
done
ls build/guest
