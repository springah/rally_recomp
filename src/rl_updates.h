// The update check: this port's side of src/update/self_update.h, which is
// shared with the sibling ports and names no game. Nothing is asked of the
// network until the player asks.
//
// Two ways in. `rally --update` opens the set-up window (src/launcher) on its
// Updates page, which asks, downloads and installs. While the game runs, a page
// of the settings menu can ask (Ask, Poll) and, for a newer release, hand over
// to the first (QuitAndUpdate): the install replaces rally.exe, which cannot
// happen under a running game.
#pragma once

#include "update/self_update.h"

#include <filesystem>
#include <functional>
#include <optional>
#include <string>

namespace rl_updates {

// Which repository and bundle: this port's releases, as
// scripts/stage_release.ps1 names them.
recomp::update::Config Config();

// RECOMPLAUNCHER=1 (RecompLauncher sets it for every game it starts): the launcher
// installs and updates the game, so this program does not. The menu's Updates page
// and the set-up window say so instead, --update does nothing, Ask asks nobody.
bool ByLauncher();
inline constexpr const char* kByLauncher =
    "RecompLauncher started the game and updates it (the variable RECOMPLAUNCHER is set).";

// The first thing every start does, whatever it is for: the first one after an
// update checks the program's files and removes the old ones, and one after an
// update that was cut off puts the old version back. Before anything reads or
// writes beside the exe, and before a DLL that came with the program is loaded.
// Does not return when this start must not go on: it then tells the player, or
// starts the program anew. `command`: a start without a window (--prepare), which
// shows no message box. Windows only; nothing elsewhere.
void FinishUpdate(bool command);
// What FinishUpdate had to say, for the log, which was not open then.
void LogNotes();

// --update when the set-up window cannot be shown: the same check, download and
// install as plain message boxes, then the program ends. Never returns.
[[noreturn]] void RunMessageBoxes();

// For a page of the menu; one thread (the overlay's). Ask starts one request
// unless one is on its way; Poll gives the answer once it is there, and keeps
// giving it until the next Ask. The answer outlives the page.
void Ask();
bool Asking();
const std::optional<recomp::update::Release>& Poll();

// Starts this program again on its Updates page. True: the caller quits now.
// Windows only; the other systems show the release page's address instead.
bool QuitAndUpdate();

// RL_TEST_UPDATE_CHECK=<seconds>: asks, that long after the first picture, as
// the page's button would, and logs the answer. With RL_TEST_UPDATE_RESTART=1 a
// newer release is then followed by QuitAndUpdate and `quit`, as "Quit and
// update" would. From the overlay's pre-draw hook.
void RunTest(const std::function<void()>& quit);

}  // namespace rl_updates
