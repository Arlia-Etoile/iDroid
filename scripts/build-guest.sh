#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds the guest test programs (arm64e, iOS SDK) into build/guest, and the ABI tests for
# the Mac as well (below).
set -e
cd "$(dirname "$0")/.."
mkdir -p build/guest
# Build the shared Metal library once for all guest tests that embed it.
mkdir -p build/guest-shaders
xcrun -sdk iphoneos metal -mios-version-min=27.0 -c tests/guest/metaltri.metal -o build/guest-shaders/metaltri.air
xcrun -sdk iphoneos metallib build/guest-shaders/metaltri.air -o build/guest-shaders/metaltri.metallib
metal_flags="-framework Metal -framework IOSurface -Wl,-sectcreate,__DATA,__metallib,build/guest-shaders/metaltri.metallib"

for src in tests/guest/*.c tests/guest/*.m; do
  [ -f "$src" ] || continue
  name=$(basename "${src%.*}")
  extra=
  case "$name" in
    avcpreset) extra="-framework AVFoundation -framework CoreMedia" ;;
    bootfixes) extra="-lobjc" ;;
    dnslookup) extra="-framework CoreFoundation -framework SystemConfiguration" ;;
    network) extra="-framework Network" ;;
    motionattitude) extra="-framework UIKit -framework CoreMotion -framework CoreLocation" ;;
    surfaceport) extra="-framework CoreFoundation -framework IOSurface" ;;
    postersnapshot) extra="-framework UIKit -framework QuartzCore -framework CoreGraphics" ;;
    metalxr|metalmoon) extra="$metal_flags" ;;
    metaldev|metalevent|metalheap) extra="-framework Metal" ;;
    metalrecord) extra="-framework Metal -framework IOSurface -framework CoreVideo" ;;
    tone) extra="-framework AVFAudio" ;;
    surfacetiles) extra="-framework IOSurface" ;;
    atxwrite) extra="-framework CoreGraphics -framework ImageIO -framework IOSurface" ;;
    metaltri|metalsurf|metalblur|metalfetch|metalroute|metalphoto|metalpvrtc)
      # Their shaders (metaltri's), compiled here and carried in the binary.
      extra="$metal_flags" ;;
  esac
  xcrun -sdk iphoneos clang -arch arm64e -miphoneos-version-min=27.0 -O1 -g \
    -fobjc-arc -framework Foundation -framework IOKit $extra -lsqlite3 "$src" -o "build/guest/$name"
  # csreplace reads its own signature (csops), so it needs one: the iOS link leaves none.
  if [ "$name" = csreplace ]; then codesign -f -s - "build/guest/$name"; fi
done
# location's reader: the same program, entitled to the host's fix (tests/guest/location.c).
cp build/guest/location build/guest/location-reader
codesign -f -s - --entitlements tests/guest/location-reader.entitlements build/guest/location-reader
# Run the placeholder checks as a provider and as a resolver.
cp build/guest/fpguard build/guest/fpguard-prov
codesign -f -s - --entitlements tests/guest/fpdir-provider.entitlements build/guest/fpguard-prov
cp build/guest/fpguard build/guest/fpguard-res
codesign -f -s - --entitlements tests/guest/fpdir-resolver.entitlements build/guest/fpguard-res
cp build/guest/fpdownload build/guest/fpdownload-prov
codesign -f -s - --entitlements tests/guest/fpdir-provider.entitlements build/guest/fpdownload-prov
cp build/guest/fpevict build/guest/fpevict-prov
codesign -f -s - --entitlements tests/guest/fpdir-provider.entitlements build/guest/fpevict-prov
# The ABI tests (tests/abi), each built twice from the one source: for iOS, as abi-NAME beside
# the others, to run under ikernel; and for this Mac itself (build/abi/xnu), whose XNU says
# what they have to record (scripts/test-abi.sh).
mkdir -p build/abi/xnu
for src in tests/abi/*.c; do
  name=$(basename "${src%.c}")
  extra=
  case "$name" in
    iomatch) extra="-framework IOKit -framework CoreFoundation" ;;
  esac
  xcrun -sdk iphoneos clang -arch arm64e -miphoneos-version-min=27.0 -O1 -g $extra "$src" -o "build/guest/abi-$name"
  xcrun -sdk macosx clang -arch arm64 -O1 -g $extra "$src" -o "build/abi/xnu/$name"
done
ls build/guest
