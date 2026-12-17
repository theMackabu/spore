#pragma once

#include "abi/linux/shared/layout.h"

static inline uint64_t timespec_to_scheduler_ticks(const struct timespec64 *timeout) {
  if ((uint64_t)timeout->tv_sec >= UINT64_MAX / 100) { return UINT64_MAX; }
  uint64_t ticks =
    (uint64_t)timeout->tv_sec * 100ull + ((uint64_t)timeout->tv_nsec * 100ull + 999999999ull) / 1000000000ull;
  return ticks == 0 ? 1 : ticks;
}
