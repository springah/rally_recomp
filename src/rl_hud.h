// [Graphics] hud_position: where the race HUD sits on a picture wider than 16:9.
// "centre" (the default): all of it in the 16:9 block in the middle, with the
// menus. "edges": the race times go to the left edge of the screen and
// position, lap, ghost and record times and the rev counter to the right edge,
// each as far from its edge as on a 16:9 screen. Same key and words as
// daytona_recomp's. Does nothing at 16:9 and narrower. See rl_hud.cpp.
#pragma once

#include <string>
#include <string_view>

namespace rl_hud {

// rl_settings LoadIni: the text of the key, nullptr when the file has none.
// False when it is neither word. RL_HUD_POSITION=<centre|edges> overrides the
// file for one run (a test switch).
bool SetFromIni(const std::string* text);
// The settings menu: takes effect at the next picture. False: not one of the words.
bool Pick(std::string_view text);
// What is in force: "centre" or "edges".
std::string Setting();
// The overlay's pre-draw hook, at every picture: RL_TEST_HUD_POSITION=
// <swap>:<centre|edges>[,...] picks that at that swap, as the row would.
void RunTest();

// ---- for the renderer (rl_plume.cpp), on the game's thread

// A corner of the game's 2D that belongs at an edge comes marked: its x, on the
// screen's -1..1, is this much further out. Taken off by the renderer, which
// moves the corner to the edge instead of squeezing it into the middle block.
constexpr float kMark = 16.0f;
// Whether marked corners may come at all (edges was in force once in this run).
bool MarksPossible();
// The draw being made is the rev counter's ring, and the counter is at the right edge.
bool RingAtEdge();

}  // namespace rl_hud
