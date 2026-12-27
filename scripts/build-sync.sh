#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds the daemon that shares the phone's data with iOS (guest/sync, arm64e, iOS SDK) into
# build/guest-sync/idroid-sync, ad hoc signed with its entitlements. The app puts it into the
# root's /usr/libexec while anything is shared (GuestFiles, PhoneSync) and fwprep registers its
# job. It is put in its place only once it is signed.
set -eu
cd "$(dirname "$0")/.."
O=build/guest-sync
mkdir -p "$O"
T="$O/idroid-sync.new"
rm -f "$T"
trap 'rm -f "$T"' EXIT
xcrun -sdk iphoneos clang -arch arm64e -miphoneos-version-min=27.0 -O1 -Wall -fobjc-arc \
  -framework Foundation -lsqlite3 guest/sync/*.m -o "$T"
codesign -f -s - --entitlements guest/sync/entitlements.plist "$T"
mv "$T" "$O/idroid-sync"
ls -l "$O/idroid-sync"
