#include "../src/print_clock.h"
#include <cassert>
#include <cstdio>
int main() {
  PrintClock p;
  bool obs = false;
  uint32_t end = 1800000000;
  p.begin(9000);
  p.report(0, end);
  assert(p.resolve(end, 99000, obs) == end - 90 && obs);
  p.report(end - 5100, end);
  p.report(0, end);
  assert(p.resolve(end, 99000, obs) == end - 5100 && !obs);
  p.begin(0);
  p.report((end - 700) * 1000ULL, end);
  assert(p.resolve(end, 6000, obs) == end - 700 && !obs);
  p.begin(0xfffff000);
  assert(p.resolve(end, 904, obs) == end - 5 && obs);
  p.begin(500);
  assert(p.resolve(end, 990, obs) == 0 && !obs);
  p.report(end + 5, end);
  assert(p.resolve(end, 50500, obs) == end - 50 && obs);
  assert(p.resolve(0, 6500, obs) == 0);
  puts("7 print clock checks passed");
}
