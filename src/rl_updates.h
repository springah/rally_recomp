// The update check: this port's side of the menu library's updater
// (ports_menu_files/self_update.h), which the sibling ports have too and which
// names no game.
//
// Every start asks GitHub once by itself (AskAtStart), with 3 seconds for all of it,
// unless [Updates] check_at_start in rally.ini is false. On Windows a newer release is a
// question in the set-up window before the game starts; elsewhere it is a notice in the
// running game. Everything else is asked of the network only when the player asks.
//
// Two ways in for him. `rally --update` opens the set-up window (src/launcher) on its
// Updates page, which asks, downloads and installs. While the game runs, a page
// of the settings menu can ask (Ask, Poll) and, for a newer release, hand over
// to the first (QuitAndUpdate): the install replaces rally.exe, which cannot
// happen under a running game.
#pragma once

#include <ports_menu_files/self_update.h>

#include <filesystem>
#include <functional>
#include <optional>
#include <string>

namespace pmenu {
struct SetupUpdates;
}

namespace rl_updates {

// Which repository and bundle: this port's releases, as
// scripts/stage_release.ps1 names them. An update never touches rally.ini, and the
// version before stays in the folder "previous version" beside rally.exe, if that can be
// done: the first start of the new version moves it there (FinishUpdate).
pmenu::update::Config Config();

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
// What FinishUpdate and AskAtStart had to say, for the log, which was not open then.
void LogNotes();

// The check that this start makes by itself: begins it and returns at once. Call it once,
// when rally.ini has been read and FinishUpdate has run. It asks nobody when the player has
// switched it off, when a launcher does the updates, when `has_other_work` (--update, which
// asks by itself, and a scripted set-up), and in a run nobody watches: no message boxes
// (pmenu::update::BoxesOff), or one of RL_QUIT_AFTER, RL_NOAUDIO, RL_AUTOPILOT_SCRIPT,
// RL_MENU_SCRIPT, RL_KEY_TEST, REX_PAD_SCRIPT, MNK_KEY_SCRIPT.
// RECOMP_UPDATE_TEST_START=1, and only with a stand-in for GitHub, makes the check in such a
// run all the same: for the tests of the check itself.
void AskAtStart(bool has_other_work);
// Its answer: Look() says at once how it stands. kNothing when nobody was asked. Any thread.
pmenu::update::StartCheck AtStart();

// --update when the set-up window cannot be shown: the same check, download and
// install as plain message boxes, then the program ends. Never returns.
[[noreturn]] void RunMessageBoxes();

// For a page of the menu; one thread (the overlay's). Ask starts one request
// unless one is on its way; Poll gives the answer once it is there, and keeps
// giving it until the next Ask. The answer outlives the page.
void Ask();
bool Asking();
const std::optional<pmenu::update::Release>& Poll();

// Starts this program once more with this run's command line plus --update, so that
// its set-up window opens on the Updates page. True: the caller quits now. Windows
// only; the other systems show the release page's address instead.
bool QuitAndUpdate();

// The updater as the set-up window's Updates page asks for it (ports_menu/setup_pages.h):
// check, download and install, restart, each on the updater's own threads, and what
// AskAtStart found. `skip`: the player does not want to be asked about that release again;
// it is to be written to rally.ini.
// RL_UPDATE_LATE=<seconds> (test runs, and only with a stand-in for GitHub): the
// install's answer is given that much later, as to a window that stood still meanwhile.
pmenu::SetupUpdates ForSetupWindow(std::function<void(const std::string& tag)> skip);
// RL_UPDATE_AUTO="install,restart" (the same): that page's buttons as if they were
// pressed (pmenu::SetupHost::test_press). install: "Download and install"; restart:
// "Restart now"; cancel: "Cancel" while it downloads; quit: the program's own way out
// while the files are being exchanged. For the question at the start: yes, not now, skip.
// "Open the release page" cannot be.
bool TestPresses(const char* button);

// RL_TEST_UPDATE_CHECK=<seconds>: asks, that long after the first picture, as
// the page's button would, and logs the answer. With RL_TEST_UPDATE_RESTART=1 a
// newer release is then followed by QuitAndUpdate and `quit`, as "Quit and
// update" would. From the overlay's pre-draw hook.
void RunTest(const std::function<void()>& quit);

}  // namespace rl_updates
