#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds the wallpaper daemon (guest/wallpaper, arm64e, iOS SDK) into
# build/guest-wallpaper/idroid-wallpaperd, ad hoc signed with its entitlements. The app puts
# it into the root's /usr/libexec at every boot (GuestFiles); scripts/install-wallpaper.sh
# does from a computer.
set -e
cd "$(dirname "$0")/.."
O=build/guest-wallpaper
mkdir -p "$O"
xcrun -sdk iphoneos clang -arch arm64e -miphoneos-version-min=27.0 -O1 -g -Wall -fobjc-arc \
  -framework Foundation guest/wallpaper/idroid-wallpaperd.m -o "$O/idroid-wallpaperd"
rm -rf "$O/idroid-wallpaperd.dSYM"
codesign -f -s - --entitlements guest/wallpaper/entitlements.plist "$O/idroid-wallpaperd" 2>/dev/null
ls -l "$O/idroid-wallpaperd"
