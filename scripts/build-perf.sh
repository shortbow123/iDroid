#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds Perf (guest/perf: an iOS app that measures the device it runs on; arm64, iOS SDK)
# into build/guest-perf/Perf.ipa, ad hoc signed. Share the file to iDroid on the phone
# ("Install in iOS") to put it on the Home Screen. Unlike the rest of guest/ it is not part
# of the APK, and it is built as App Store apps are (arm64, from iOS 15 on), so the same
# app, signed with a certificate of your own, also runs on an iPhone, to compare.
set -e
cd "$(dirname "$0")/.."
O=build/guest-perf
APP=$O/Payload/Perf.app
rm -rf "$O" && mkdir -p "$APP"
# The shaders, compiled here: Metal finds default.metallib in the bundle.
xcrun -sdk iphoneos metal -mios-version-min=15.0 -c guest/perf/perf.metal -o "$O/perf.air"
xcrun -sdk iphoneos metallib "$O/perf.air" -o "$APP/default.metallib"
xcrun -sdk iphoneos clang -arch arm64 -miphoneos-version-min=15.0 -O2 -g -Wall -fobjc-arc \
  -framework UIKit -framework Foundation -framework QuartzCore -framework CoreGraphics -framework Metal \
  guest/perf/main.m guest/perf/workloads.c -o "$APP/Perf"
rm -rf "$APP/Perf.dSYM"
cp guest/perf/Info.plist "$APP/Info.plist"
python3 guest/perf/gen_icon.py "$APP"
# dyld loads nothing unsigned; any signature does (ad hoc, of the whole bundle).
codesign -f -s - "$APP" 2>/dev/null
(cd "$O" && zip -qr Perf.ipa Payload)
ls -l "$O/Perf.ipa"
