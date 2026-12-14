// SPDX-License-Identifier: GPL-3.0-or-later

#include "sensors.h"

#include <atomic>
#include <cmath>
#include <ctime>
#include <new>

#include "log.h"
#include "shm.h"

namespace idroid::sensors {
namespace {

struct Shared {
  shm::Lock lock;
  std::atomic<uint32_t> fix_generation{0};
  bool has_fix = false;
  Fix fix{};
  int64_t fix_at_ms = 0;  // CLOCK_MONOTONIC (shared across every guest process)
};
Shared* g_shared = nullptr;

int64_t now_ms() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

bool clearing(const Fix& f) {
  return std::isnan(f.latitude) && std::isnan(f.longitude) && f.horizontal_accuracy < 0;
}

bool valid(const Fix& f) {
  return std::isfinite(f.latitude) && std::isfinite(f.longitude) && f.latitude >= -90 && f.latitude <= 90 &&
         f.longitude >= -180 && f.longitude <= 180 && std::isfinite(f.horizontal_accuracy) &&
         f.horizontal_accuracy > 0;
}

}  // namespace

void init() { g_shared = new (shm::alloc(sizeof(Shared))) Shared(); }

void report_location(const Fix& f) {
  if (!g_shared) return;
  const bool clear = clearing(f);
  if (!clear && !valid(f)) return;
  bool first = false, cleared = false;
  {
    shm::Hold hold(g_shared->lock);
    if (clear) {
      if (!g_shared->has_fix) return;  // nothing to forget
      g_shared->has_fix = false;
      g_shared->fix = Fix{};
      cleared = true;
    } else {
      first = g_shared->fix_generation.load(std::memory_order_relaxed) == 0;
      g_shared->has_fix = true;
      g_shared->fix = f;
      g_shared->fix_at_ms = now_ms();
    }
    g_shared->fix_generation.fetch_add(1, std::memory_order_release);
  }
  // Never log coordinates; only note when the first fix arrives and when sharing stops.
  if (first) logf("ikernel: location: first fix (accuracy %.0f m)", f.horizontal_accuracy);
  if (cleared) logf("ikernel: location: the host stopped sharing its location");
}

bool location(Fix* out, uint32_t* generation, int64_t* age_ms) {
  *generation = 0;
  if (!g_shared) return false;
  shm::Hold hold(g_shared->lock);
  *generation = g_shared->fix_generation.load(std::memory_order_relaxed);
  if (!g_shared->has_fix) return false;
  *out = g_shared->fix;
  *age_ms = now_ms() - g_shared->fix_at_ms;
  return true;
}

}  // namespace idroid::sensors
