// The game's achievements under the native renderer. The SDK keeps them (the
// list from the player's own game, the unlocks in <user data>/achievements) but
// wires its list, its "unlocked" notice and the answer to the game's own
// Achievements entry to a drawer of its own, which the native renderer does not
// have. Here they are wired to the settings menu instead (rl_menu.h), which has
// the list as a page and shows the notice. (daytona_recomp's "Achievements" in
// src/main.cpp.)
#pragma once

#include <functional>
#include <vector>

#include <rex/system/achievement_manager.h>

namespace rex::system {
class KernelState;
}

namespace rl_achievements {

// The screen that shows the list. Called on one of the game's threads when the
// game's own Achievements entry is chosen. True: it opens, and `on_closed` is
// called exactly once when it has closed (not from the overlay's draw: it takes
// the kernel's lock). False: the game is told at once that it has closed.
using ListScreen = std::function<bool(std::function<void()> on_closed)>;

// RallyApp::OnPostSetup, before the game runs.
void Attach(rex::system::KernelState* kernel, ListScreen open);

// What has been unlocked since the last call, for the menu to show. The game's
// thread, from the overlay's pre-draw hook, at every picture.
// RL_TEST_ACHIEVEMENTS=<seconds>: that long after the first picture, writes the
// list to the log and sends the notice for its first entry the way a real
// unlock's comes. Unlocks nothing.
std::vector<rex::system::AchievementEvent> TakeUnlocked();

// Before the menu goes: lets go of the kernel.
void Detach();

}  // namespace rl_achievements
