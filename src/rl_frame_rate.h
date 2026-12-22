// SEGA Rally Online Arcade -- more pictures per second than the game asks for,
// at the game's own speed. See rl_frame_rate.cpp.
//
// The setting is rally.ini's [Display] refresh_rate (the key daytona_recomp uses):
//   game      what the game itself does: 60 in the menus, 30 in a race (the default)
//   60        60 everywhere
//   display   as many pictures per second as the display shows
//   <number>  that many pictures per second, 61 to 480
// The race itself is stepped by the game's own 16 ms timer and each picture is
// drawn part of the way between two steps, so the cars and the clock keep their
// speed whatever this says. Native renderer only.

#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace rl_frame_rate {

// From rally.ini before the game starts, or from the settings screen at any
// time (it takes effect at the next picture). False when the text is not one
// of the values above; the setting is left as it was then.
bool Set(std::string_view text);

// The setting as it is written to the ini: "game", "60", "display" or the number.
std::string Setting();

// Reads the rate of the display the game's window is on (for "display"). Call
// once the window exists, with its native handle; it is asked again now and
// then while the game runs.
void ReadDisplayRate(void* native_window);

// That rate, rounded; 0 when it is not known.
int DisplayRate();

// How many displays there are, for the settings menu's Monitor row; 0 when it is
// not known.
int MonitorCount();

// Pictures per second asked for; 0 = the game's own.
int Rate();

// The game called D3DDevice_SetRenderState_PresentInterval(value); lr says from where.
void GameSetsInterval(uint32_t value, uint32_t lr);

// Before each of the library's Swaps, on the game's thread, with the device
// structure: puts the presentation interval the setting calls for into it and
// keeps the native renderer's vblank tick at the right rate.
void BeforeSwap(uint8_t* device);

}  // namespace rl_frame_rate
