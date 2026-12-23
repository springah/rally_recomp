// SEGA Rally Online Arcade -- the settings of the in-game menu (rl_menu.h): what
// each one is, where rally.ini keeps it, what it is now and how a change reaches
// the game.
//
// The menu starts from the values in force, so what the command line or a test
// switch made of a setting is what it shows, and rally.ini is only written to for
// a value the player changed in the menu (ports_menu_rexglue/cvar_settings.h).
// Keys, choices and words are daytona_recomp's wherever the setting is the same.
#pragma once

#include <ports_menu_rexglue/cvar_settings.h>

#include <functional>
#include <string>
#include <vector>

namespace rex::input {
class InputSystem;
}

namespace rl_menu {

struct SettingsHost {
  pmenu::rexglue::SettingsFile file;   // rally.ini
  int monitors = 0;                    // how many there are; 0 = not known
  // What the two window settings do with a new value ("true", "1600x900").
  // MakeGameMenu fills them in; an empty second one = the size waits for the next
  // start.
  std::function<void(const std::string&)> set_fullscreen, set_window_size;
  // The SDK's input, for the steering wheel's settings (MakeGameMenu fills it in).
  std::function<rex::input::InputSystem*()> input;
};

// Every setting of the menu.
std::vector<pmenu::rexglue::HostSetting> Settings(const SettingsHost& host);

}  // namespace rl_menu
