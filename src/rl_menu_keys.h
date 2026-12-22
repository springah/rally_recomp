// SEGA Rally Online Arcade -- the keyboard keys of the in-game menu (rl_menu.h):
// which rows Controls > Keyboard keys has.
#pragma once

#include <ports_menu_rexglue/keys_page.h>

#include <span>

namespace rl_menu {

// In the page's order. Without the keys nobody has seen the game read (the right
// stick, the two stick buttons, the guide button): those stay lines of rally.ini,
// and the menu neither shows nor writes them.
std::span<const pmenu::rexglue::KeyRow> KeyRows();

}  // namespace rl_menu
