// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of how short of memory the jetsam shedder finds the host (kernel/memlevel.h):
// /proc/meminfo's fields, the memorystatus level, and when free memory or free swap sheds.
//   scripts/test-host.sh
#include <cstdio>

#include "../../kernel/memlevel.h"

using namespace idroid::memlevel;

static int failures;

static void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

static Sample gb(double total, double avail, double swap_total, double swap_free) {
  Sample s;
  s.total_kb = static_cast<long>(total * 1048576);
  s.avail_kb = static_cast<long>(avail * 1048576);
  s.swap_total_kb = static_cast<long>(swap_total * 1048576);
  s.swap_free_kb = static_cast<long>(swap_free * 1048576);
  return s;
}

int main() {
  // A phone's meminfo: MemAvailable before SwapTotal, SwapCached between them.
  const char* text =
      "MemTotal:        7245688 kB\n"
      "MemFree:          112344 kB\n"
      "MemAvailable:    1013396 kB\n"
      "Buffers:            2048 kB\n"
      "Cached:          1203400 kB\n"
      "SwapCached:        40960 kB\n"
      "Active:          2000000 kB\n"
      "SwapTotal:       8388604 kB\n"
      "SwapFree:         917504 kB\n"
      "Dirty:               128 kB\n";
  Sample s;
  check(parse(text, s), "meminfo parses");
  check(s.total_kb == 7245688 && s.avail_kb == 1013396, "MemTotal and MemAvailable read");
  check(s.swap_total_kb == 8388604 && s.swap_free_kb == 917504, "SwapTotal and SwapFree read, not SwapCached");
  check(level(s) == 13, "level is MemAvailable as a percentage of MemTotal");
  check(swap_free_pct(s) == 10, "free swap as a percentage of swap");
  // 13% available shed nothing before; with swap 90% full it now sheds extensions.
  check(pressure(s) == Pressure::extensions, "13% available, 10% swap free: extensions (memory over 12%)");

  Sample none;
  check(!parse("MemFree: 1 kB\n", none), "meminfo without MemTotal or MemAvailable is refused");
  check(!parse("", none), "empty meminfo is refused");
  check(level(Sample{}) == 80, "no sample answers the old constant 80");

  // Memory alone, as before.
  check(pressure(gb(8, 2, 0, 0)) == Pressure::none, "25% available, no swap: nothing");
  check(pressure(gb(8, 0.9, 0, 0)) == Pressure::extensions, "11% available, no swap: extensions");
  check(pressure(gb(8, 0.4, 0, 0)) == Pressure::severe, "5% available, no swap: severe");
  check(pressure(gb(8, 0.9, 4, 4)) == Pressure::extensions, "11% available, swap empty: extensions");

  // Swap counts only with memory also getting short.
  check(pressure(gb(8, 3, 4, 0.2)) == Pressure::none, "37% available, swap 95% full: nothing");
  check(pressure(gb(8, 1.8, 4, 0.8)) == Pressure::none, "22% available, swap 80% full: nothing");
  check(pressure(gb(8, 1.4, 4, 0.8)) == Pressure::extensions, "17% available, swap 80% full: extensions");
  check(pressure(gb(8, 1.4, 4, 1.2)) == Pressure::none, "17% available, swap 70% full: nothing");
  check(pressure(gb(8, 1.4, 4, 0.4)) == Pressure::extensions, "17% available, swap 90% full: extensions only");
  check(pressure(gb(8, 0.9, 4, 0.4)) == Pressure::severe, "11% available, swap 90% full: severe");
  check(pressure(gb(8, 0.9, 4, 0.8)) == Pressure::extensions, "11% available, swap 80% full: extensions");

  // A swap too small to count is no signal.
  check(swap_free_pct(gb(8, 1.4, 0.1, 0)) == 100, "swap under 256 MB is not counted");
  check(pressure(gb(8, 1.4, 0.1, 0)) == Pressure::none, "17% available, tiny full swap: nothing");

  printf("%s\n", failures ? "FAILED" : "all passed");
  return failures ? 1 : 0;
}
