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

// Before anything else starts: takes away what an earlier update left behind.
// A file that was moved aside and never replaced (an update that was cut off)
// goes back to its name instead. It looks only whether the new file is there,
// not whether it is whole: next to a damaged one the old copy is still removed.
// Does nothing while another window of this program is installing, as far as it
// can tell: one that was started by another path to the same folder, or by
// another Windows user, it does not see.
void CleanUp();
// What CleanUp had to say, for the log, which was not open then; empty: nothing.
const std::string& CleanUpNote();

// Around an install: other starts of this same program keep their hands off its
// files meanwhile (CleanUp, with its limits). False: another one is installing
// already, or has the message boxes of RunMessageBoxes open.
bool BeginInstall();
void EndInstall();

// --update when the set-up window cannot be shown: the same check, download and
// install as plain message boxes, then the program ends. Says so when another
// window is at it already. Never returns.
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
