// SPDX-License-Identifier: BSD-2-Clause-Patent
// CPU demand of an SCMI performance domain.
//
// The cores of a domain share one clock, so the domain must run fast enough
// for the most demanding task on any of its cores. Busy time per core over a
// sampling window loses a task that moves between cores: a thread that never
// stops running but hops between two cores leaves each of them partly idle,
// and the window says neither core needs the clock. The demand has to follow
// the task. The scheduler reports every context switch to the performance
// controller (sched_perfcontrol csw), with the thread's own controller state;
// from those on-core intervals each thread keeps a utilisation that travels
// with it, as Linux PELT does (kernel/sched/pelt.c): geometric decay with a
// 32 ms half-life, running time adds, waiting and sleeping time decays.
// A core's task demand is the utilisation of the thread on it, or of the last
// one when it idles, and the most any thread had when it left that core since
// the previous sample. The window busy time is kept beside it for its quicker
// rise: the governor takes the larger of the two.
#pragma once
#include <stdint.h>
#include "Scmi.h"

namespace pianothermal::governor {

constexpr unsigned kFracBits = 30;
constexpr uint64_t kOneFrac = uint64_t(1) << kFracBits;
constexpr uint32_t kUtilOne = 1u << 20;   // thread utilisation 1.0
constexpr uint32_t kSlotOne = 1u << 10;   // per-core snapshot 1.0

// 2^(-k/32), 2^(-k/1024) and 2^(-k/32768) in Q30, k = 0..31.
constexpr uint32_t kHalf32[32] = {
  1073741824, 1050733751, 1028218693, 1006186087, 984625594, 963527098, 942880699, 922676710,
  902905651, 883558244, 864625413, 846098274, 827968132, 810226483, 792865000, 775875538,
  759250125, 742980960, 727060411, 711481005, 696235434, 681316545, 666717336, 652430958,
  638450708, 624770026, 611382493, 598281827, 585461881, 572916640, 560640218, 548626854};
constexpr uint32_t kHalf1024[32] = {
  1073741824, 1073015252, 1072289173, 1071563584, 1070838486, 1070113879, 1069389763, 1068666136,
  1067942999, 1067220351, 1066498193, 1065776523, 1065055341, 1064334647, 1063614442, 1062894723,
  1062175491, 1061456746, 1060738488, 1060020715, 1059303428, 1058586627, 1057870310, 1057154479,
  1056439131, 1055724268, 1055009888, 1054295992, 1053582579, 1052869649, 1052157201, 1051445235};
constexpr uint32_t kHalf32768[32] = {
  1073741824, 1073719111, 1073696399, 1073673687, 1073650976, 1073628265, 1073605554, 1073582844,
  1073560135, 1073537426, 1073514718, 1073492010, 1073469302, 1073446595, 1073423888, 1073401182,
  1073378477, 1073355772, 1073333067, 1073310363, 1073287659, 1073264956, 1073242253, 1073219551,
  1073196849, 1073174148, 1073151447, 1073128747, 1073106047, 1073083348, 1073060649, 1073037950};

// What remains after dt of something that halves every halfLife (same units), in Q30.
inline uint64_t remains(uint64_t dt, uint64_t halfLife)
{
  if (!halfLife) return 0;
  uint64_t halvings = dt / halfLife;
  if (halvings >= kFracBits) return 0;
  uint64_t step = ((dt - halvings * halfLife) * 32768 + halfLife / 2) / halfLife;
  if (step >= 32768) { step = 0; ++halvings; }
  uint64_t f = kHalf32[step >> 10];
  f = (f * kHalf1024[(step >> 5) & 31] + kOneFrac / 2) >> kFracBits;
  f = (f * kHalf32768[step & 31] + kOneFrac / 2) >> kFracBits;
  return f >> halvings;
}

inline uint32_t grow(uint32_t util, uint32_t one, uint64_t f)
{
  return one - uint32_t((uint64_t(one - util) * f + kOneFrac / 2) >> kFracBits);
}
inline uint32_t fade(uint32_t util, uint64_t f)
{
  return uint32_t((uint64_t(util) * f + kOneFrac / 2) >> kFracBits);
}

// Kept in the thread's perfcontrol state; only the core switching the thread touches it.
struct ThreadLoad {
  uint64_t stamp;   // last update; 0 before the first switch seen
  uint32_t util;    // kUtilOne = always running
};

// One core. slot = (stamp - base) << 12 | running << 11 | utilisation in kSlotOne units.
struct CoreLoad {
  uint64_t slot;
  uint32_t peak;    // kSlotOne units
};

class Tracker {
 public:
  static constexpr unsigned kCores = 64;
  uint64_t halfLife = 0;   // timestamp units
  uint64_t base = 0;       // a timestamp before the first switch
  CoreLoad cores[kCores]{};

  // A switch on core `cpu` at `now`; nullptr for the idle thread.
  void contextSwitch(unsigned cpu, uint64_t now, ThreadLoad *off, ThreadLoad *on)
  {
    if (cpu >= kCores) return;
    CoreLoad &core = cores[cpu];
    uint32_t left = 0;
    if (off) {
      if (off->stamp && now > off->stamp) off->util = grow(off->util, kUtilOne, remains(now - off->stamp, halfLife));
      off->stamp = now;
      left = off->util >> 10;
      uint32_t seen = __atomic_load_n(&core.peak, __ATOMIC_RELAXED);
      while (left > seen &&
             !__atomic_compare_exchange_n(&core.peak, &seen, left, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
      }
    }
    const uint64_t since = now > base ? now - base : 0;
    uint64_t slot = since << 12 | left;
    if (on) {
      if (on->stamp && now > on->stamp) on->util = fade(on->util, remains(now - on->stamp, halfLife));
      on->stamp = now;
      slot = since << 12 | 1u << 11 | on->util >> 10;
    }
    __atomic_store_n(&core.slot, slot, __ATOMIC_RELAXED);
  }

  // The core's task demand at `now`, kSlotOne units; starts the next peak window.
  uint32_t sample(unsigned cpu, uint64_t now)
  {
    if (cpu >= kCores) return 0;
    CoreLoad &core = cores[cpu];
    const uint64_t slot = __atomic_load_n(&core.slot, __ATOMIC_RELAXED);
    const uint32_t peak = __atomic_exchange_n(&core.peak, 0, __ATOMIC_RELAXED);
    const uint64_t stamp = base + (slot >> 12);
    const uint32_t util = uint32_t(slot & 2047);
    const uint64_t f = now > stamp ? remains(now - stamp, halfLife) : kOneFrac;
    const uint32_t current = (slot >> 11 & 1) ? grow(util, kSlotOne, f) : fade(util, f);
    return current > peak ? current : peak;
  }
};

constexpr unsigned kTargetPermille = 800, kBoostPermille = 900;

// The level for a load (permille of the current level's time); 25% headroom as Linux schedutil,
// a saturated domain goes straight to its fastest level.
inline unsigned loadLevel(const scmi::Domain &dom, unsigned current, unsigned permille)
{
  if (!dom.count) return 0;
  if (permille >= kBoostPermille || current >= dom.count) return dom.count - 1;
  return scmi::slowestAtLeast(dom, uint32_t(uint64_t(dom.levels[current].khz) * permille / kTargetPermille));
}

// Combine an explicit sysctl ceiling with the board's Power Saver / display-off ceiling (0 = uncapped).
inline unsigned effectiveCapKhz(unsigned manualCapKhz, unsigned saverCapKhz, bool powerSaver, bool displayDark)
{
  unsigned cap = manualCapKhz;
  if ((powerSaver || displayDark) && saverCapKhz && (!cap || saverCapKhz < cap))
    cap = saverCapKhz;
  return cap;
}

// Select the target SCMI performance index under the active mode, ceiling and thermal pressure.
inline unsigned selectTargetLevel(const scmi::Domain &dom, int mode, int savedLevel, unsigned fixedKhz,
                                  int currentLevel, unsigned demandPermille, unsigned capKhz, unsigned pressure)
{
  if (!dom.count) return 0;
  unsigned target = dom.count - 1;
  if (mode == 0 && savedLevel >= 0 && unsigned(savedLevel) < dom.count) target = unsigned(savedLevel);
  if (mode == 1 && fixedKhz) target = scmi::fastestAtMost(dom, fixedKhz);
  if (mode == 2 && currentLevel >= 0) target = loadLevel(dom, unsigned(currentLevel), demandPermille);
  if (capKhz) {
    const unsigned ceiling = scmi::fastestAtMost(dom, capKhz);
    if (target > ceiling) target = ceiling;
  }
  if (pressure == 2) target = 0;
  else if (pressure == 1 && target) --target;
  return target;
}

// Stretch the poll timer while the display is off and no thermal trip is active.
inline unsigned pollIntervalMs(unsigned baseMs, unsigned darkMs, bool displayDark, bool thermalActive)
{
  if (displayDark && !thermalActive && darkMs > baseMs) return darkMs;
  return baseMs;
}

// Query SCMI hardware clock level only when uncached or periodically for verification.
inline bool needsScmiRefresh(int cachedLevel, uint64_t polls, unsigned verifyEvery = 60)
{
  return cachedLevel < 0 || (verifyEvery && (polls % verifyEvery) == 0);
}

}  // namespace pianothermal::governor
