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

// From the game's XInputGetState, after it ran (`user` as the game asked,
// `state_ea` its X_INPUT_STATE): paused, the game is handed a pad at rest
// (connected, nothing pressed); afterwards the release rule below applies. The
// same while the settings menu has the input (rl_menu.h), with no pause: the
// race and the sound go on. The keyboard and the mouse buttons reach the game
// only here: the SDK's keyboard driver turns them into buttons, triggers and
// sticks of user 0's pad.
void FilterPad(uint8_t* base, uint32_t user, uint32_t state_ea);

// From the game's XInputGetKeystroke(Ex): true = hand the game "no keystroke"
// (X_ERROR_EMPTY). Paused, and at the first call after a resume, whatever the
// SDK queued is read and dropped, so nothing typed during the pause arrives
// afterwards. (Rally makes no such call that was ever seen; this is a guard.)
bool DropKeystrokes();

// The release rule (the options menu's contract: closing it with A, Space or
// Enter must not also press that in the game). One per pad user.
//
// What is "held": each of the 16 buttons, each trigger past XInput's trigger
// threshold, each stick out of XInput's dead zone (bits 16..19 of the masks).
// At every read the game makes while not paused, Filter notes what the game
// was handed. Arm() is called when the pause ends; at the next
// read, whatever is held now that the game had NOT been handed held before the
// pause is kept from it (button up, trigger 0, stick centred) until it has been
// seen let go once. What the game already saw held (the accelerator held
// through the menu, a steering stick) carries on at once: it is no new press.
// After the settings menu (AfterMenu) it is another rule, the library's
// (ports_menu.h, "Input"): only BUTTONS held now are kept, all of them, for the
// game was handed none while the menu was open and would take each for a new
// press. The triggers and the sticks act as soon as the menu gives the input
// back: a player who closes the menu with the accelerator down wants to drive
// on. The menu gives it back when no key, no button and no stick past half way
// is held any more, or one second after the close (the library's rule).
// Not thread-safe: the caller keeps Arm, AfterMenu and Filter apart.
// RL_TEST_PAUSE_RELEASE=off turns the rule off (a control for its test).
struct PadReading {
    uint16_t buttons = 0;
    uint8_t left_trigger = 0, right_trigger = 0;
    int16_t lx = 0, ly = 0, rx = 0, ry = 0;
};
class ReleaseRule {
public:
    static constexpr uint32_t kLeftTrigger = 1u << 16, kRightTrigger = 1u << 17, kLeftStick = 1u << 18,
                              kRightStick = 1u << 19;
    static uint32_t Held(const PadReading& r);
    // The pause has ended: applied at the next Filter.
    void Arm();
    // The settings menu has given the input back: likewise.
    void AfterMenu();
    // What the game is about to be handed, changed in place. Returns the parts
    // kept from it (0: untouched).
    uint32_t Filter(PadReading& r, uint32_t user);

private:
    uint32_t seen_ = 0;      // held in what the game was last handed
    uint32_t kept_ = 0;      // held at the resume, new to the game, not yet let go
    bool armed_ = false;
    bool after_menu_ = false;
};

}  // namespace rl_pause
