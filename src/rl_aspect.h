// The picture's shape ([Graphics] aspect_ratio): a 3D scene wider (or narrower)
// than the game's 16:9, with the same vertical view. See rl_aspect.cpp.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace rl_aspect {

// [Graphics] aspect_ratio from rally.ini (nullptr: no such key): `W:H`, a
// number such as 2.37, or `auto` (the window's shape). False when the text is
// none of those or out of range (4:3 to 32:9); the setting then stays 16:9.
// RL_ASPECT=<the same> overrides the file for one run (a test switch).
bool SetFromIni(const std::string* text);

// The settings menu, and RL_TEST_ASPECT: a new setting while the game runs. The game's
// camera takes it at its next projection, the renderer at its next frame.
// False when the text is not understood (nothing changes then).
bool Pick(std::string_view text);

// The setting in force, as rally.ini spells it: "16:9", "21:9", "auto", ...
std::string Setting();

// Width over height of the picture in force: 16/9 unless something else is set.
float Wanted();

// The renderer, once a frame: the window's client size, for `auto`. The shape
// follows the window once its size has stood still for a few frames, so a
// window being dragged does not remake every picture every frame.
void SetWindowSize(uint32_t width, uint32_t height);

}  // namespace rl_aspect
