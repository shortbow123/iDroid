// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// How short the host is of memory, from /proc/meminfo, for pid 1's process shedder (jetsam,
// proc.cpp) and the guest's memorystatus level.
//
// XNU's memorystatus kills low-priority processes for two shortages: free pages, and room in
// the compressor (its "compressor space shortage" cause). Android's counterpart of the
// compressor is zram swap, and on an 8 GB phone that is where iOS runs out first: kswapd keeps
// MemAvailable above the shedder's 12% line by pushing pages into zram, so the shedder never
// fires while the phone thrashes, and lmkd (which also watches free swap, by default down to
// 10%) kills the whole app. issue #586 on a Galaxy S23 (8 GB): kswapd at 91% CPU, over 5 GB of
// swap in use, then the panel SIGKILLed. So swap that is nearly full counts as pressure too,
// as long as available memory is also getting short: swap full of other Android apps' pages
// on a phone with room to spare is no reason to shed anything.
//
// Header-only, so tests/host/memleveltest.cpp checks the same code the kernel runs.

#include <cstdio>
#include <cstring>

namespace idroid::memlevel {

struct Sample {
  long total_kb = 0;       // MemTotal
  long avail_kb = 0;       // MemAvailable
  long swap_total_kb = 0;  // SwapTotal (zram on Android)
  long swap_free_kb = 0;   // SwapFree
};

// Reads the four fields from the text of /proc/meminfo (they may come in any order).
// False when MemTotal or MemAvailable is missing.
inline bool parse(const char* text, Sample& s) {
  s = Sample{};
  bool total = false, avail = false;
  for (const char* line = text; line && *line;) {
    long v = 0;
    if (sscanf(line, "MemTotal: %ld", &v) == 1) {
      s.total_kb = v;
      total = true;
    } else if (sscanf(line, "MemAvailable: %ld", &v) == 1) {
      s.avail_kb = v;
      avail = true;
    } else if (sscanf(line, "SwapTotal: %ld", &v) == 1) {
      s.swap_total_kb = v;
    } else if (sscanf(line, "SwapFree: %ld", &v) == 1) {
      s.swap_free_kb = v;
    }
    line = strchr(line, '\n');
    if (line) ++line;
  }
  return total && avail && s.total_kb > 0;
}

inline long clamp_pct(long v) { return v < 0 ? 0 : v > 100 ? 100 : v; }

// Available memory as a percentage of total memory: the guest's memorystatus level (XNU's
// direction, falling as pressure rises).
inline int level(const Sample& s) {
  if (s.total_kb <= 0) return 80;
  return static_cast<int>(clamp_pct(s.avail_kb * 100 / s.total_kb));
}

// Free swap as a percentage of swap; 100 with no swap worth counting (none, or under 256 MB).
inline int swap_free_pct(const Sample& s) {
  if (s.swap_total_kb < 256 * 1024) return 100;
  return static_cast<int>(clamp_pct(s.swap_free_kb * 100 / s.swap_total_kb));
}

enum class Pressure {
  none,
  extensions,  // shed on-demand extensions (widget and poster .appex processes)
  severe,      // shed non-core system daemons too
};

// Memory alone, as before: under 12% available sheds extensions, under 6% daemons too.
// With swap, extensions go once free swap is under 25% and available memory under 20%, and
// daemons once free swap is under 15% (ahead of lmkd's default 10%) and available memory under
// 12%.
inline Pressure pressure(const Sample& s) {
  const int mem = level(s);
  const int swap = swap_free_pct(s);
  if (mem < 6 || (swap < 15 && mem < 12)) return Pressure::severe;
  if (mem < 12 || (swap < 25 && mem < 20)) return Pressure::extensions;
  return Pressure::none;
}

}  // namespace idroid::memlevel
