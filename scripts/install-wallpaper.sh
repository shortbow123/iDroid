#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Puts the wallpaper daemon (guest/wallpaper, built by scripts/build-wallpaper.sh) into the
# root on the device, /usr/libexec/idroid-wallpaperd (IDROID_TARGET as for scripts/device.sh).
# Its launchd job is `fwprep job`'s / `fwprep data`'s, which scripts/prepare-data.sh runs:
# run this before it, as scripts/boot.sh does.
#   scripts/install-wallpaper.sh [IMAGE.jpg]
# With an image, also puts it where the daemon looks (as the app's Wallpaper.java does), to
# try the daemon without the app: the Home Screen shows it at the next boot.
set -e
cd "$(dirname "$0")/.."
. scripts/device.sh
B=build/guest-wallpaper/idroid-wallpaperd
if [ ! -f "$B" ]; then
  echo "no wallpaper daemon: scripts/build-wallpaper.sh has not run" >&2
  exit 0
fi
dsh "mkdir -p $D/root/usr/libexec"
dput "$B" "$D/root/usr/libexec/idroid-wallpaperd"
dsh "chmod 755 $D/root/usr/libexec/idroid-wallpaperd"
if [ -n "$1" ]; then
  W=$D/root/private/var/mobile/Media/iDroidWallpaper
  dsh "mkdir -p $W"
  dpush "$1" "$W/image.jpg.part"
  dsh "mv $W/image.jpg.part $W/image.jpg"
fi
