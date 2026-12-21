// SEGA Rally Online Arcade -- a sampling profile of the frame thread
// (RL_PROFILE=<start>,<length>). See rl_profile.cpp.

#pragma once

namespace rl_profile {

// Call from the frame thread (each Swap will do): the first call starts the
// sampler when RL_PROFILE is set, the rest do nothing.
void OnFrameThread();

}  // namespace rl_profile
