#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Builds the unified iDroid guest daemon (guest/daemon, Swift + Objective-C/C)
# for iOS/iPadOS (build/guest-daemon/idroid-daemon) and tvOS
# (build/guest-daemon/idroid-daemon-tvos), without their local symbols and ad hoc signed with
# its entitlements. The builds with all symbols stay in the derived data.
set -eu
cd "$(dirname "$0")/.."

CONFIGURATION="${IDROID_DAEMON_CONFIGURATION:-Release}"
DERIVED_DATA="${IDROID_DAEMON_DERIVED_DATA:-/private/tmp/idroid-daemon-deriveddata}"
PROJECT="guest/daemon/IDroidDaemon.xcodeproj"
ENTITLEMENTS="guest/daemon/Configuration/VPhoneDaemon.entitlements"
OUT="build/guest-daemon"
mkdir -p "$OUT"

# Build iOS/iPadOS binary. arm64 only: of a fat file ikernel runs the first arm64 slice for an
# iOS guest (read_macho_header in kernel/loader.cpp), so an arm64e one would never run.
xcodebuild \
  -project "$PROJECT" \
  -scheme idroid-daemon \
  -configuration "$CONFIGURATION" \
  -sdk iphoneos \
  -derivedDataPath "$DERIVED_DATA" \
  ARCHS=arm64 ONLY_ACTIVE_ARCH=NO CODE_SIGNING_ALLOWED=NO \
  SUPPORTS_MACCATALYST=NO EFFECTIVE_PLATFORM_NAME=-iphoneos \
  build

# Apple TV guests run idroid-daemon built against the AppleTVOS SDK so `#if os(tvOS)`
# branches in idroid-daemon and IcliKit match tvOS. AppleTVOS lacks IOKit.framework
# in the SDK even though tvOS ships it, so retarget iPhoneOS's IOKit.tbd for tvOS.
TVOS_FRAMEWORKS="$DERIVED_DATA/tvos-frameworks"
IPHONEOS_IOKIT="$(xcrun --sdk iphoneos --show-sdk-path)/System/Library/Frameworks/IOKit.framework/Versions/A"
rm -rf "$TVOS_FRAMEWORKS"
mkdir -p "$TVOS_FRAMEWORKS/IOKit.framework"
cp -R "$IPHONEOS_IOKIT/Headers" "$TVOS_FRAMEWORKS/IOKit.framework/Headers"
sed -E -e 's/, *arm64e?\.[a-z0-9]+-ios//g' -e 's/arm64e?-ios/arm64-tvos, arm64e-tvos/' \
  "$IPHONEOS_IOKIT/IOKit.tbd" > "$TVOS_FRAMEWORKS/IOKit.framework/IOKit.tbd"
if ! grep -q 'arm64-tvos' "$TVOS_FRAMEWORKS/IOKit.framework/IOKit.tbd" || \
   grep -q -- '-ios[] ,]' "$TVOS_FRAMEWORKS/IOKit.framework/IOKit.tbd"; then
  echo "build-daemon.sh: could not retarget iPhoneOS IOKit.tbd for tvOS" >&2
  exit 1
fi

xcodebuild \
  -project "$PROJECT" \
  -scheme idroid-daemon \
  -configuration "$CONFIGURATION" \
  -sdk appletvos \
  -derivedDataPath "$DERIVED_DATA" \
  ARCHS=arm64 ONLY_ACTIVE_ARCH=NO CODE_SIGNING_ALLOWED=NO \
  SUPPORTS_MACCATALYST=NO EFFECTIVE_PLATFORM_NAME=-appletvos \
  FRAMEWORK_SEARCH_PATHS="$TVOS_FRAMEWORKS" \
  build

IOS_BIN="$DERIVED_DATA/Build/Products/${CONFIGURATION}-iphoneos/idroid-daemon"
TVOS_BIN="$DERIVED_DATA/Build/Products/${CONFIGURATION}-appletvos/idroid-daemon"

# Guard against Swift 6.4 strongly importing _swift_initBorrow, missing on 26.x guests, and
# libswiftCompatibilitySpan, missing on iOS 18: swift-collections and SwiftNIO name Span in code
# the daemon does not call, so the project links the library weakly.
for bin in "$IOS_BIN" "$TVOS_BIN"; do
  if otool -l "$bin" | grep -B3 libswiftCompatibilitySpan | grep -q 'LC_LOAD_DYLIB$'; then
    echo "build-daemon.sh: $bin does not start without libswiftCompatibilitySpan" >&2
    exit 1
  fi
  if nm -u "$bin" | grep -q '_swift_initBorrow'; then
    echo "build-daemon.sh: $bin requires _swift_initBorrow" >&2
    exit 1
  fi
done

T="$(mktemp -d "$OUT/.stage.XXXXXX")"
trap 'rm -rf "$T"' EXIT
cp "$IOS_BIN" "$T/idroid-daemon"
cp "$TVOS_BIN" "$T/idroid-daemon-tvos"
# Before signing, which covers the symbol table.
strip -S -x "$T/idroid-daemon" "$T/idroid-daemon-tvos"
codesign -f -s - --entitlements "$ENTITLEMENTS" "$T/idroid-daemon"
codesign -f -s - --entitlements "$ENTITLEMENTS" "$T/idroid-daemon-tvos"
mv -f "$T/idroid-daemon" "$OUT/idroid-daemon"
mv -f "$T/idroid-daemon-tvos" "$OUT/idroid-daemon-tvos"
ls -l "$OUT/idroid-daemon" "$OUT/idroid-daemon-tvos"
