#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds the location daemon (guest/location, arm64e, iOS SDK) into
# build/guest-location/idroid-location, ad hoc signed with its entitlements. The app puts it
# into the root's /usr/libexec at every boot (GuestFiles) and fwprep registers its job.
# It is built and signed beside its place and put there only once both are done: a binary
# without its entitlements could read no fix.
set -eu
cd "$(dirname "$0")/.."
O=build/guest-location
mkdir -p "$O"
T="$O/idroid-location.new"
rm -f "$T"
trap 'rm -f "$T"' EXIT
xcrun -sdk iphoneos clang -arch arm64e -miphoneos-version-min=27.0 -O1 -Wall -fobjc-arc \
  -framework Foundation -framework CoreLocation -framework ExternalAccessory guest/location/idroid-location.m -o "$T"
codesign -f -s - --entitlements guest/location/entitlements.plist "$T"
mv "$T" "$O/idroid-location"
ls -l "$O/idroid-location"
