// The keys worth knowing (settings, fullscreen, achievements), shown at the top of the first
// pictures of a run for ten seconds, and a line for a race at the bottom. Both are notices
// of the settings menu's library, in its look and text size; here is what they say and when.
// [Display] startup_hint = false in rally.ini turns the keys off.
#pragma once

#include "rl_menu.h"

#include <string>

namespace rl_start_hint {

// The game's thread, from the overlay's pre-draw hook, at every picture: shows the keys at the
// first call, and what Say was given since the last one. `ini_trouble` is how many lines of
// rally.ini were not understood: that is said even with the keys switched off,
// because the log is the only other place that says it. `old_saves`: the folder with
// saves this start does not use (rl_data_folder::OldSavesPlace), or empty; said as well.
void Show(rl_menu::GameMenu& menu, int ini_trouble, const std::string& old_saves);

// A line for a race: at the bottom, because the game has its course bar and countdown at the
// top, for ten seconds from the next picture on. It takes the place of one still up. Any thread.
void Say(std::string text);

}  // namespace rl_start_hint
