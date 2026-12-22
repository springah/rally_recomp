// SEGA Rally Online Arcade -- the keyboard keys of the in-game menu (rl_menu_keys.h).

#include "rl_menu_keys.h"

namespace rl_menu {
namespace {

// A race reads the triggers and the game's menus read the stick's up and down:
// each pair below is one key by default (Up and W, Down and S), and may be. Every
// other key counts in both places, or was not shown to count in only one.
constexpr const char* kRace = "race";
constexpr const char* kMenus = "menus";

// What the pad's buttons do is the game's own Controls page, configuration 1, the
// one a new save has, checked in a race where it could be seen. Its other
// configurations move them: the help names the button then.
constexpr pmenu::rexglue::KeyRow kKeyRows[] = {
    {"keybind_lstick_left", "Steer left", "", "Also left in the game's menus."},
    {"keybind_lstick_right", "Steer right", "", "Also right in the game's menus."},
    {"keybind_right_trigger", "Accelerate", kRace, "May be the same key as Menu up."},
    {"keybind_left_trigger", "Brake", kRace, "May be the same key as Menu down."},
    {"keybind_x", "Brake / reverse", "", "The pad's X button, in the game's own control configuration 1."},
    {"keybind_b", "Handbrake / back", "", "The pad's B button. The handbrake is control configuration 1; it goes back in "
                                          "the game's menus in every one."},
    {"keybind_left_shoulder", "Shift down", "", "The pad's left shoulder, in the game's own control configuration 1."},
    {"keybind_right_shoulder", "Shift up", "", "The pad's right shoulder, in the game's own control configuration 1."},
    {"keybind_back", "Change camera", "", "The pad's Back button, in the game's own control configuration 1."},
    {"keybind_y", "Look back", "", "The pad's Y button. For as long as it is held."},
    {"keybind_a", "Confirm", "", "The pad's A button. Also accelerates in a race, in control configuration 1."},
    {"keybind_lstick_up", "Menu up", kMenus, "Up in the game's own menus. May be the same key as Accelerate."},
    {"keybind_lstick_down", "Menu down", kMenus, "Down in the game's own menus. May be the same key as Brake."},
    {"keybind_start", "Pause", "", "Also starts the game at the title."},
    {"keybind_dpad_up", "Driver names", "", "The pad's D-pad up, in the game's own control configuration 1."},
    {"keybind_dpad_down", "D-pad down", "", "The game's own controls page names nothing for it in a race."},
    {"keybind_dpad_left", "Steer left (D-pad)", "", "The pad's D-pad left."},
    {"keybind_dpad_right", "Steer right (D-pad)", "", "The pad's D-pad right."},
    {"bind_fullscreen", "Fullscreen", "", "Changes between fullscreen and a window."},
    {"bind_achievements", "Achievements", "", "Opens this menu on the achievements, and closes it."},
};

}  // namespace

std::span<const pmenu::rexglue::KeyRow> KeyRows() { return kKeyRows; }

}  // namespace rl_menu
