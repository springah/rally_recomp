// RL_PACING_LOG=1 (rl_timing_probe.cpp): how long the port's own work in the
// middle of a present takes.
#pragma once

#include <chrono>

namespace rl_timing {

// Around the overlay's pre-draw hook (the settings menu's Frame and the small
// things beside it), on the game's frame thread. Every five seconds: how many,
// the mean, the longest, and how many took over a millisecond.
class HookTime {
 public:
    HookTime();
    ~HookTime();

 private:
    std::chrono::steady_clock::time_point start_;
};

}  // namespace rl_timing
