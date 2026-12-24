// SEGA Rally Online Arcade -- the pad's left stick as steering: dead zone and speed
// (rl_stick.cpp).
#pragma once

namespace rl_stick {

// Takes the settings up, and every later change of them. Once, before the game starts.
void Start();

// [Controller] stick_dead_zone as a part of the stick's travel (0.2 = the game's own).
float DeadZone();

}  // namespace rl_stick
