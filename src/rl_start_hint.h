// The keys worth knowing (settings, fullscreen, achievements), shown at the top of the first
// pictures of a run for ten seconds, as in daytona_recomp. The SDK shows such a
// line under its own presenter only; under the native renderer this is it.
// [Display] startup_hint = false in rally.ini turns it off.
#pragma once

#include <string>

struct ImFont;
namespace rex::ui {
class ImGuiDrawer;
}

namespace rl_start_hint {

// The game's thread, from the overlay's pre-draw hook, at every picture: shows
// the line at the first call and does nothing afterwards. `pick_font` gives the
// overlay's font for a window height. `ini_trouble` is how many lines of
// rally.ini were not understood: that is said even with the keys switched off,
// because the log is the only other place that says it. `old_saves`: the folder with
// saves this start does not use (rl_data_folder::OldSavesPlace), or empty; said as well.
void ShowOnce(rex::ui::ImGuiDrawer* drawer, ImFont* (*pick_font)(float display_height), int ini_trouble,
              const std::string& old_saves);

// Another line, for a race: at the bottom, where the game's HUD has nothing, for ten
// seconds from the next picture on; it takes the place of one still up. Any thread.
void Say(std::string text);

// Before the drawer goes: a line still up is taken away.
void Shutdown();

}  // namespace rl_start_hint
