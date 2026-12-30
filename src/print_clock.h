#pragma once
#include <stdint.h>
struct PrintClock {
  uint32_t firstMs = 0, start = 0;
  void begin(uint32_t ms) {
    firstMs = ms;
    start = 0;
  }
  void report(uint64_t value, uint32_t now) {
    if (value >= 1000000000000ULL) value /= 1000;
    if (value >= 1700000000ULL && value <= UINT32_MAX && (now < 1700000000 || value <= now)) start = (uint32_t)value;
  }
  uint32_t resolve(uint32_t end, uint32_t ms, bool& observed) const {
    observed = false;
    if (end < 1700000000) return 0;
    if (start && end > start && end - start < 14 * 86400) return start;
    const uint32_t elapsed = (ms - firstMs) / 1000;
    if (!elapsed || elapsed >= 14 * 86400) return 0;
    observed = true;
    return end - elapsed;
  }
};
