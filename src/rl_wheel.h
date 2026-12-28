// SEGA Rally Online Arcade -- the steering wheel: the thin layer between the
// SDK's wheel and the game (rl_wheel.cpp says how the game reads one).
#pragma once

#include "rally_init.h"

#include <cstdint>
#include <string>

namespace rl_wheel {

// From the game's XInputGetState, after it answered and before the settings
// menu's cut (rl_pause.h, FilterPad): the wheel's steering, pedals and paddles go
// into player 1's pad in a race, and the game is made to look at its controller
// again when a wheel has appeared or gone (one answer "not connected": ctx.r3).
void AfterGetState(PPCContext& ctx, uint8_t* base, uint32_t user, uint32_t state_ea);

// For the stick settings (rl_stick.cpp), in a race. The record of player 1's gamepad
// when `driver` is that player's, `actions` are the gamepad's and its layout is one of
// the two with the game's dead zone; else 0.
uint32_t PadOfPlayer1(const uint8_t* base, uint32_t driver, uint32_t actions);
// A person on this PC drives this car.
bool DrivenHere(const uint8_t* base, uint32_t car);

// [Wheel] force_feedback_checked: the wheel and the direction with which the player
// has tried which way the forces go (rl_menu_wheel.cpp, "Before the first race").
// With another wheel or direction a race's force is held to 25 % of the wheel's.
// Any thread; taken up at the game's next look at its pads.
void SetChecked(const std::string& what);
std::string ThisWheel();   // what to store for the wheel in use now; empty: none
bool Checked();            // that is what is stored
bool PushesPlayed();       // both test pushes, with this wheel and direction, in this run

// The window came to the front or left it (the window's listener, UI thread).
// Without it there is no force, and the game is given the wheel at rest: SDL stops
// telling where it is.
void SetFocused(bool focused);

// Before the port ends the process itself (rex::FlushAndEndProcess): no force stays on the wheel.
void StopForces();

// A TEST SWITCH, before the SDK's input starts. RL_WHEEL_PROBE=1: player 1 has a
// force feedback wheel that is not there (the SDK's dry run: every force the game
// sends is logged); the pad or the keyboard steers it. =2: it drives by itself in
// a race, full throttle and a slow weave.
void PrepareProbe();

}  // namespace rl_wheel
