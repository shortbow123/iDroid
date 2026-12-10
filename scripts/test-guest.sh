#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Runs the guest tests that check themselves (each prints "done" when everything held) on
# the device, one ikernel per test, and the host-side tests. A test that fails has the end of
# its output shown, and of a second run with --log missing. Needs scripts/build.sh and
# scripts/build-guest.sh to have run. Stops a system booted with scripts/boot.sh; with
# IDROID_TARGET=app the tests run on the app's firmware beside the app's system, which goes
# on (scripts/run.sh); with IDROID_TARGET=local they run on this machine (arm64 Linux), no
# device and no adb.
#   scripts/test-guest.sh [test...]
cd "$(dirname "$0")/.."
TESTS="${*:-foundation spawn fork xpcreply xpcburst manyports portsets surfacetiles bigdir volattr clone mementry workloops workloop_sync bootfixes killed mincore persona settid isa portchurn devid workgroup remapshare vmcopy sendonce machnotify rwlock semshare surfaceport network dnssd}"
failed=0
for t in $TESTS; do
  out=$(scripts/run.sh /usr/local/bin/$t 2>&1)
  if printf '%s\n' "$out" | grep -q '^done$'; then
    echo "ok      $t"
  else
    # What it printed, and once more with what ikernel does not implement in the log.
    echo "FAILED  $t"
    printf '%s\n' "$out" | tail -20 | sed 's/^/        /'
    scripts/run.sh --log missing /usr/local/bin/$t 2>&1 | tail -40 | sed 's/^/        | /'
    failed=1
  fi
done
if [ -z "$*" ]; then
  if scripts/test-host.sh 2>&1 | grep -q '^done$'; then echo "ok      locktest (host)"; else echo "FAILED  locktest (host)"; failed=1; fi
fi
exit $failed
