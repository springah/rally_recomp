// SEGA Rally Online Arcade -- the steering wheel in the settings menu: the
// library's pages (ports_menu_rexglue/wheel_pages.h) with this game's words.
#pragma once

#include <ports_menu_rexglue/wheel_pages.h>

#include <functional>
#include <vector>

namespace rl_menu {

// `menu`: for the pages, not needed for the settings alone.
pmenu::rexglue::WheelHost WheelRows(std::function<rex::input::InputSystem*()> input, pmenu::Menu* menu = nullptr);
// The pages' settings and this game's own, [Wheel] force_feedback_checked.
std::vector<pmenu::rexglue::HostSetting> GameWheelSettings(const pmenu::rexglue::WheelHost& wheel);

}  // namespace rl_menu
