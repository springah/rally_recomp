// SEGA Rally Online Arcade -- holding the game still while one of this port's
// own screens is up (a TRIAL for the shared options menu's pause hook).
//
// Paused, the game's frame thread runs none of the game's tasks (no menu, demo
// or race update, no input read by them) and presents the last picture again at
// the game's own rate, so the overlay is still drawn over it at every swap. The
// race's 16 ms worker makes no steps, the race's frame function is not handed
// the paused time when it resumes, and the game's sound is held (the SDK's
// AudioSystem::Pause: the device plays silence). Nothing changes until
// Set(true) is called; today only the test switch below calls it.
//
// RL_TEST_PAUSE=<start s>,<length s>[;<start s>,<length s>...]: pause at those
// seconds after the process started, for that long. RL_TEST_PAUSE_SOUND=keep
// leaves the sound running while paused (to hear the difference), and
// RL_TEST_PAUSE_CLOCK=1 also holds the game's own clock (its menu timers).
#pragma once

#include <cstdint>

namespace rex::audio {
class AudioSystem;
}

namespace rl_pause {

// Any thread, any time (the menu's set_paused). Takes effect at the start of
// the game's next frame, on the game's frame thread.
void Set(bool paused);
// What is in force now.
bool Paused();

// The game's sound system, to hold it while paused (null: the sound is left alone).
void SetAudioSystem(rex::audio::AudioSystem* audio);

// From the race's fixed-step counter (sub_82681310 called by the 16 ms worker),
// after it ran: `acc` is the counter in host memory. Paused, the steps it made
// are dropped; just after a resume, they are logged.
void AfterRaceTicks(uint8_t* acc);

// From the game's XInputGetState, after it ran: paused, the game is handed a pad
// at rest (connected, nothing pressed).
void FilterPad(uint8_t* base, uint32_t state_ea);

}  // namespace rl_pause
