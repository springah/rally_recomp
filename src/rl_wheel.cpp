// SEGA Rally Online Arcade -- the steering wheel (rl_wheel.h).
//
// The game has the Xbox 360 wheel in it: a steering model of its own, a button
// layout, forces, pages under Options. It reads the wheel through the ordinary
// pad state (left stick X steers, the triggers are the pedals, RB / LB shift).
// The SDK finds a wheel through SDL, gives it to player 1 and reports that pad as
// a wheel (SubType 2). It passes on the wheel's buttons, not its axes. Read from
// the recompiled code, 2026-12-23:
//
//   * sub_8259E078 (every frame) reads the four pads; a pad that was absent and
//     is present now goes through sub_8259D0F0, which asks for the capabilities:
//     the only place where SubType is looked at. The pad's record (2496 bytes)
//     has "connected" at +48, "ready" at +60 and its kind at +2480 (1 = a wheel).
//     On a PC the keyboard is player 1's pad from the first read, and SDL may
//     report the wheel later: so when the kind and the SDK disagree, the game is
//     given one answer "not connected" and does its own disconnect and connect.
//   * A wheel that is plugged in and not in use must not get in a gamepad's way. The
//     game is told of it only once it was used (Awake: turned, a pedal or a button
//     pressed); until then player 1 has a gamepad as before (sub_824F4C60). And in
//     each race the wheel takes the steering, the pedals and the forces only from
//     the moment it is moved in that race.
//   * The connect gives the player the wheel ("active device", 0x829CA954 + 136 x
//     player: 1 = wheel), its layout and its force effect. A car chooses its
//     steering model when it is set up (sub_826E45F0: car +2132, 0 = pad, 1 =
//     wheel); here it follows who has the car, the pad or the wheel.
//   * The wheel's steering model (sub_826E9948) is a straight line and reaches
//     full lock at 62.5 % of the stick, and nothing in the game asks how far the
//     wheel turns: the numbers were made for the one wheel it knows, which turns
//     270 degrees (kWheelOfTheGame).
//   * Gears (sub_826E3C30, once a step for each car): the car's bytes +7297 and
//     +7298 ask for one gear up or down. The gearbox ([[[model +4] +4] +24]) has
//     the gear at +8, the one it is changing to at +12 and their number at +28; 0
//     is reverse, 1 neutral, 2 first (the rev counter, sub_82696680, looks the
//     same number up in "RN123456789").
//
// Forces: one constant force, made once at the connect and given a new size at
// every step of a race (XInputdFFUpdateEffect; sub_826E9948 works it out), a pause
// and a continue around it, and the rumble. The game sends them through the
// kernel's XInputdFF* calls, which the SDK answers; what is here is around them:
//
//   * the sign alone says which way a push goes (rl_settings.cpp sets the SDK's
//     wheel_force_feedback_ignore_direction_flag): the game sends signed sizes, and
//     the flag that would turn them around is on every one of them;
//   * a push is held to a quarter of the wheel's force until the player has tried
//     which way it goes, with this wheel and this direction (SetChecked);
//   * no force (HoldForces) while the settings menu has the input or the window is
//     not in front: the game is given a wheel at rest then, and would push for that
//     one; nor before the wheel was moved in this race;
//   * two faults of the game: an event made at every update and never closed
//     (sub_8259D7C0), and a rumble value that loses its high bits (sub_8259CB60).

#include "rl_wheel.h"

#include "rl_guest_mem.h"
#include "rl_start_hint.h"
#include "rl_stick.h"

#include <ports_menu_rexglue/overlay_menu.h>   // InputClaimed

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/input/input_system.h>
#include <rex/input/pad_script.h>
#include <rex/input/wheel.h>
#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>

#include <SDL3/SDL.h>
#include <fmt/format.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace rl_wheel {
namespace {

using rex::input::WheelState;

// Lock to lock, the wheel the game's steering was made for: Microsoft's for the
// console. No number in the game says so; [Wheel] rotation is what a player sets.
constexpr float kWheelOfTheGame = 270.0f;

// Player 1's record, once a pad has connected.
constexpr uint32_t kRecordSize = 2496;
constexpr uint32_t kConnected = 48, kReady = 60, kHasForces = 2472, kKind = 2480;
constexpr uint32_t kKindWheel = 1;
std::atomic<uint32_t> g_record{0};

// The players (9280 bytes each) and which device each one drives with.
constexpr uint32_t kPlayers = 0x82BD3AC0, kPlayerSize = 9280, kPlayerCount = 6;
constexpr uint32_t kActiveDevice = 0x829CA954, kActiveSize = 136;
// Player 1's button layouts, by the word before kActiveDevice (0 and 1: a gamepad's two).
constexpr uint32_t kLayouts = 0x82BD1E80;

// Pad reads since the race last moved this player's car. It is moved on the grid and
// in a race, not in the game's pause menu, its other menus or the title's demo.
std::atomic<int> g_reads_since_step{1000};
constexpr int kDrivingReads = 4;   // the race reads the pads once a step; a little room for a late one

constexpr float kPedalDown = 0.8f;   // of its way: down, whatever it was before

// The wheel has the car (MovedInThisRace); until then the pad does.
std::atomic<bool> g_has_the_car{false};

// What the lever of an H-pattern shifter says: 0 = none, or in neutral.
std::atomic<uint32_t> g_lever{0};

uint32_t Load(const uint8_t* base, uint32_t ea) {
    uint32_t v;
    std::memcpy(&v, base + ea, 4);
    return std::byteswap(v);
}
void Store16(uint8_t* p, uint16_t v) {
    p[0] = uint8_t(v >> 8);
    p[1] = uint8_t(v);
}
// The word at `ea`, 0 where nothing can be read.
uint32_t Follow(const uint8_t* base, uint32_t ea) {
    return ea >= 0x10000 && rl_guest_mem::Readable(ea, 4) ? Load(base, ea) : 0;
}

rex::input::InputSystem* Input() {
    auto* kernel_state = REX_KERNEL_STATE();
    auto* emulator = kernel_state ? kernel_state->emulator() : nullptr;
    return emulator ? static_cast<rex::input::InputSystem*>(emulator->input_system()) : nullptr;
}

double Seconds() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - rex::input::PadScriptClockStart()).count();
}

int Probe() {
    static const int mode = [] {
        const char* v = std::getenv("RL_WHEEL_PROBE");
        return v != nullptr ? std::atoi(v) : 0;
    }();
    return mode;
}

bool LogOn() {
    static const bool on = std::getenv("RL_INPUT_LOG") != nullptr;
    return on;
}

int Percent(float f) { return int(std::lround(f * 100.0f)); }

// RL_INPUT_LOG: what the game was given of the wheel, on a change of 5 % and at
// most four times a second.
void LogGiven(float steering, const WheelState& state) {
    if (!LogOn() || pmenu::rexglue::InputClaimed()) return;   // (FilterPad gives it nothing while the menu is open)
    struct Given {
        int steering, accelerator, brake, shift, gear;
    };
    const Given now{Percent(steering), Percent(state.accelerator), Percent(state.brake),
                    state.shift_up ? 1 : state.shift_down ? -1 : 0, state.gear};
    static Given last{-999, 0, 0, 0, 0};
    static double said_at = -1.0;
    static uint32_t lines = 0;
    const bool pressed = now.shift != last.shift || now.gear != last.gear;
    const auto moved = [](int a, int b) { return std::abs(a - b) >= 5; };
    if (!pressed && !moved(now.steering, last.steering) && !moved(now.accelerator, last.accelerator) &&
        !moved(now.brake, last.brake)) {
        return;
    }
    const double t = Seconds();
    if ((!pressed && t - said_at < 0.25) || ++lines > 1000) return;
    said_at = t;
    last = now;
    REXLOG_WARN("wheel: the game is given steering {} %, accelerator {} %, brake {} %, shift {}, lever {}",
                now.steering, now.accelerator, now.brake, now.shift, now.gear);
}

// ------------------------------------------------------------- the window in front

// A test run's window is not in front, and its wheel is a stand-in: focus is the
// script's there. RL_WHEEL_FOCUS="90:out 95:in" (the clock of REX_PAD_SCRIPT).
bool Unattended() {
    static const bool on = Probe() != 0 || std::getenv("REX_FAKE_JOYSTICKS") != nullptr ||
                           std::getenv("RL_WHEEL_PLUG") != nullptr;
    return on;
}

struct TimedWord {
    double at;
    bool in;
};
std::vector<TimedWord> InOutScript(const char* variable) {
    std::vector<TimedWord> all;
    const char* v = std::getenv(variable);
    std::string_view text(v != nullptr ? v : "");
    while (!text.empty()) {
        const size_t space = text.find(' ');
        const std::string item(text.substr(0, space));
        text = space == std::string_view::npos ? std::string_view{} : text.substr(space + 1);
        if (item.ends_with(":in") || item.ends_with(":out")) all.push_back({std::atof(item.c_str()), item.ends_with(":in")});
    }
    return all;
}

std::atomic<bool> g_focused{false};          // the window's own word
std::atomic<bool> g_scripted_focus{true};

bool InFront() { return Unattended() ? g_scripted_focus.load() : g_focused.load(); }

void RunFocusScript() {
    static std::vector<TimedWord> steps = InOutScript("RL_WHEEL_FOCUS");
    while (!steps.empty() && Seconds() >= steps.front().at) {
        g_scripted_focus.store(steps.front().in);
        REXLOG_WARN("RL_WHEEL_FOCUS: as if the window {}", steps.front().in ? "had the focus again" : "had lost the focus");
        steps.erase(steps.begin());
    }
}

// No force while `hold`, and the title's own again after it: at its next update,
// fading in (the SDK).
void HoldForces(rex::input::InputSystem* input, bool hold) {
    static bool held = false;
    if (input == nullptr || hold == held) return;
    held = hold;
    input->WheelFFHold(rex::input::kWheelUserIndex, hold);
    REXLOG_WARN("wheel: the game's force is {}", hold ? "held off" : "let through");
}

// ---------------------------------------------------- RL_WHEEL_PLUG, a test switch

// RL_WHEEL_PLUG="90:out 95:in": at those seconds (the clock of REX_PAD_SCRIPT) the
// stand-in wheel of REX_FAKE_JOYSTICKS is unplugged, and another one plugged in.
// That one keeps its accelerator down after its first three seconds and weaves. With
// RL_WHEEL_PLUG_TURN=1 it first turns by itself from end to end for six seconds, as
// many wheels do, and is played only from the twelfth on; like a real one it says
// nothing while the window is not in front. With
// RL_WHEEL_PROBE it is the wheel that is not there which goes and comes.
double g_plugged_at = 0.0;

void SDLCALL MovePlugged(void*) {
    SDL_Joystick* joystick = nullptr;
    int count = 0;
    SDL_JoystickID* ids = SDL_GetJoysticks(&count);
    for (int i = 0; ids != nullptr && joystick == nullptr && i < count; ++i) {
        if (SDL_IsJoystickVirtual(ids[i]) && SDL_GetJoystickProductForID(ids[i]) == 0x7E57)
            joystick = SDL_GetJoystickFromID(ids[i]);
    }
    SDL_free(ids);
    if (joystick == nullptr) return;
    static const bool turns = std::getenv("RL_WHEEL_PLUG_TURN") != nullptr;
    if (turns && !InFront()) return;
    const double t = Seconds() - g_plugged_at, played = t - (turns ? 12.0 : 3.0);
    double turn = played < 0.0 ? 0.0 : 9000.0 * std::sin(played * 1.2);
    if (turns && t < 6.0) turn = 32000.0 * std::sin(t / 6.0 * 2.0 * 3.14159265);
    SDL_SetJoystickVirtualAxis(joystick, 0, Sint16(turn));
    SDL_SetJoystickVirtualAxis(joystick, 1, played < 0.0 ? Sint16(32767) : Sint16(-32768));
    SDL_SetJoystickVirtualAxis(joystick, 2, 32767);
}

void SDLCALL DoPlugStep(void* in) {
    if (in != nullptr) {
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");   // the window is not in front
        SDL_VirtualJoystickDesc desc;
        SDL_INIT_INTERFACE(&desc);
        desc.type = SDL_JOYSTICK_TYPE_WHEEL;
        desc.vendor_id = 0x346E;
        desc.product_id = 0x7E57;
        desc.naxes = 3;
        desc.nbuttons = 14;
        desc.name = "Fake Wheel plugged in later";
        desc.Update = &MovePlugged;
        g_plugged_at = Seconds();
        const SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
        REXLOG_WARN("RL_WHEEL_PLUG: {}", id != 0 ? "a stand-in wheel was plugged in" : SDL_GetError());
        return;
    }
    int count = 0;
    SDL_JoystickID* ids = SDL_GetJoysticks(&count);
    for (int i = 0; ids != nullptr && i < count; ++i) {
        if (SDL_IsJoystickVirtual(ids[i]) && SDL_GetJoystickTypeForID(ids[i]) == SDL_JOYSTICK_TYPE_WHEEL) {
            REXLOG_WARN("RL_WHEEL_PLUG: the stand-in wheel was unplugged{}",
                        SDL_DetachVirtualJoystick(ids[i]) ? "" : ": it did not work");
        }
    }
    SDL_free(ids);
}

void RunPlugScript() {
    static std::vector<TimedWord> steps = InOutScript("RL_WHEEL_PLUG");
    while (!steps.empty() && Seconds() >= steps.front().at) {
        if (Probe() != 0) {
            rex::cvar::SetFlagByName("wheel_dry_run", steps.front().in ? "true" : "false");
            REXLOG_WARN("RL_WHEEL_PLUG: the wheel of the dry run {}", steps.front().in ? "has come" : "has gone");
        } else {
            SDL_RunOnMainThread(&DoPlugStep, steps.front().in ? &g_plugged_at : nullptr, false);
        }
        steps.erase(steps.begin());
    }
}

// ------------------------------------------------------------------- the pad state

// The kind the game took player 1's pad for against what is there. True: it is to
// be told "not connected" this time.
bool HasToLookAgain(const uint8_t* base, bool wheel) {
    // A wheel that has gone in a race: for a tenth of a second, so that a picture of the
    // race falls into it and the game pauses. (One answer is enough for the menus; the
    // race looks at it only once a picture and mostly misses one.)
    static int more = 0;
    if (more > 0) {
        --more;
        return true;
    }
    const uint32_t record = g_record.load();
    if (record == 0 || Load(base, record + kConnected) == 0) return false;   // about to connect: it will ask
    static uint32_t reads = 0;   // since it was told
    if ((Load(base, record + kKind) == kKindWheel) == wheel) {
        reads = 0;
        return false;
    }
    // Told once, and once more should that not have been enough. (Never again: each
    // time brings up the pause menu in a race.)
    if (reads > 120) return false;
    if (reads++ % 120 != 0) return false;
    if (!wheel) more = 6;
    return true;
}

// ------------------------------------------------------------- is the wheel in use?

std::atomic<bool> g_awake{false};      // used since it was plugged in: the game may know of it
std::atomic<bool> g_new_race{true};    // a car was set up for player 1 since the wheel was last moved in a race
std::string g_wheel_name;              // the frame thread's

// Where the wheel and its pedals rest, and where they stood when this race began.
struct Axes {
    float at[3] = {};   // steering, accelerator, brake
};
Axes AxesOf(const WheelState& state) { return {{state.steering, state.accelerator, state.brake}}; }
Axes g_rest, g_start;
bool g_said = false;                   // the line on the screen: once for each wheel that comes into use

// The limit of FollowChecked takes something away from the force the player has set.
// (The game asks for up to 90 % of a wheel's force: at Strength 28 % and more it does,
// so with the default of 35 % too.)
bool HeldBack(rex::input::InputSystem* input) {
    rex::input::WheelFFTestInfo forces;
    return !Checked() && input != nullptr && input->GetWheelFFTestInfo(rex::input::kWheelUserIndex, &forces) &&
           forces.available && forces.enabled && float(forces.strength_percent) * 0.9f > 25.0f;
}

// At the start of a race with the wheel: which device steers, once for each that comes
// into use; and in every race that its force is held back, and where that ends.
void Say(rex::input::InputSystem* input) {
    const bool in_use = !std::exchange(g_said, true);
    if (in_use) REXLOG_WARN("wheel: on the screen: {} is in use", g_wheel_name);
    if (HeldBack(input)) {
        const bool pushes = PushesPlayed();
        REXLOG_WARN("wheel: on the screen: a race's force is held to 25 %, {}", pushes ? "the curve is asked for" : "both pushes are");
        std::string text = pushes ? "The wheel's force is held to 25 %. Hold a steady curve: does the rim pull back to straight?\n"
                                    "Then say so: F4, Controls, Steering wheel, Before the first race"
                                  : "The wheel's force is held to 25 % until you have tried which way it goes:\n"
                                    "F4, Controls, Steering wheel, Test the forces, both pushes";
        if (in_use) text += "\nThe wheel steers, not the gamepad. Off: F4, Controls, Steering wheel, Use a steering wheel";
        rl_start_hint::Say(std::move(text));
    } else if (in_use) {
        rl_start_hint::Say(g_wheel_name + " steers in a race, not the gamepad.\nTo switch it off: " +
                           "F4, Controls, Steering wheel, Use a steering wheel");
    }
}

// Learns where the wheel and its pedals rest, at every read. False until the wheel has
// stood still for two seconds after it was found: plugged in, many turn by themselves
// to find their ends, and that is nobody's hand.
// - What has stood still for half a minute rests there. So a foot that was on a pedal
//   when the wheel was found, or pedals assigned later, spoil it for that long only.
//   Not while the wheel drives (`driven`): a foot flat to the floor is no rest.
// - Nothing stands still while the window is not in front: SDL does not say then.
// - An axis the device has not reported yet reads 0, and jumps to where it is when it
//   first trembles (combined pedals: half). That is no movement: no hand and no foot
//   makes such a step in one read without going on from there.
bool Settled(const WheelState& state, bool found_now, bool driven) {
    constexpr double kStillAfterFound = 2.0, kStillIsRest = 30.0;
    static bool settled = false;
    static Axes last, still;
    static double since[3] = {};
    const Axes now = AxesOf(state);
    const double time = Seconds();
    const bool front = InFront();
    if (found_now) {
        settled = false;
        last = still = now;
        since[0] = since[1] = since[2] = time;
    }
    for (int i = 0; i < 3; ++i) {
        if (last.at[i] == 0.0f && std::abs(now.at[i]) >= 0.1f && (i == 0 || now.at[i] < kPedalDown)) {
            g_start.at[i] = now.at[i];
            if (i == 0) g_rest.at[i] = now.at[i];   // (a pedal's: PedalDown does not mind)
        }
        if (std::abs(now.at[i] - still.at[i]) > 0.05f) {
            still.at[i] = now.at[i];
            since[i] = time;
        } else if (driven || !front) {
            since[i] = time;
        } else if (time - since[i] >= kStillIsRest) {
            g_rest.at[i] = now.at[i];
        }
    }
    last = now;
    if (!settled && (state.simulated || time - since[0] >= kStillAfterFound)) {
        settled = true;
        g_rest = now;
    }
    return settled;
}

// A pedal that is really down, and not where it rests.
bool PedalDown(const Axes& now) {
    const auto down = [&now](int i) { return now.at[i] >= kPedalDown && now.at[i] - g_rest.at[i] >= 0.33f; };
    return down(1) || down(2);
}

// Turned, a pedal or a button pressed since it was plugged in. Not by a knock on the
// desk: a tenth of its turn, most of a pedal.
bool Awake(rex::input::InputSystem* input, const WheelState* state, bool driving) {
    static bool found = false;
    static std::string rest_held;   // a lever in a gear or a switch may hold a button for ever
    static bool rested = false;
    if (state == nullptr) {
        found = false;
        rested = false;
        g_awake.store(false);
        g_new_race.store(true);   // should it come back in this race, it has to be moved again
        return false;
    }
    const bool settled = Settled(*state, !std::exchange(found, true), driving && g_has_the_car.load());
    if (g_awake.load()) return true;
    if (!settled) return false;
    rex::input::WheelSetupInfo info;
    input->GetWheelSetupInfo(rex::input::kWheelUserIndex, &info);
    if (!rested) {
        rest_held = info.raw_held;
        rested = true;
    }
    if (!state->simulated && std::abs(state->steering - g_rest.at[0]) < 0.2f && !PedalDown(AxesOf(*state)) &&
        info.raw_held == rest_held) {
        return false;
    }
    g_wheel_name = info.name.empty() ? "The steering wheel" : info.name;
    REXLOG_WARN("wheel: {} was used: the game is told of it", g_wheel_name);
    g_awake.store(true);
    g_said = false;
    return true;
}

// In this race: from the first movement the wheel has the car. A pedal also counts
// when it is down and does not rest there: a foot that has been on it since before
// the start. (The lever does not: it may only be in the way.)
bool MovedInThisRace(rex::input::InputSystem* input, const WheelState& state) {
    static bool moved = false;
    const Axes now = AxesOf(state);
    if (g_new_race.exchange(false)) {
        moved = false;
        g_start = now;
    }
    const auto changed = [&now](int i) { return std::abs(now.at[i] - g_start.at[i]) >= 0.1f; };
    if (!moved && (changed(0) || changed(1) || changed(2) || PedalDown(now) || state.shift_up || state.shift_down)) {
        moved = true;
        REXLOG_WARN("wheel: moved in this race: it has the car, and the force, from now on");
        Say(input);
    }
    return moved;
}

// ------------------------------------------------- the direction was tried (SetChecked)

std::mutex g_checked_mutex;
std::string g_checked;        // [Wheel] force_feedback_checked
std::string g_this_wheel;     // the same words for the wheel in use now; empty: none
uint32_t g_pushes = 0;        // played with that one, in this run: 1 left, 2 right

// What was tried is one wheel with one direction: "346E:0004 as it is Fake Wheel".
// Another wheel, or the other direction, is not what the player said yes to.
void FollowChecked(rex::input::InputSystem* input, bool wheel) {
    static uint32_t reads = 0;
    std::string now;
    if (wheel) {
        rex::input::WheelFFTestInfo test;
        if (pmenu::rexglue::InputClaimed() && input->GetWheelFFTestInfo(rex::input::kWheelUserIndex, &test) && test.playing) {
            std::lock_guard<std::mutex> lock(g_checked_mutex);
            if (test.playing_kind == rex::input::WheelFFTestKind::kPushLeft) g_pushes |= 1;
            if (test.playing_kind == rex::input::WheelFFTestKind::kPushRight) g_pushes |= 2;
        }
        const bool same = [&] {
            std::lock_guard<std::mutex> lock(g_checked_mutex);
            return !g_this_wheel.empty();
        }();
        if (same && ++reads % 8 != 0) return;
        rex::input::WheelSetupInfo info;
        input->GetWheelSetupInfo(rex::input::kWheelUserIndex, &info);
        const bool reversed = rex::cvar::GetFlagByName("wheel_force_feedback_flip_push") == "true";
        now = fmt::format("{:04X}:{:04X} {} {}", info.vendor, info.product, reversed ? "reversed" : "as it is",
                          info.has_device ? info.name : std::string("dry run"));
        for (char& c : now) {   // it goes into a line of rally.ini
            if (c == '#' || c == ';' || c == '=' || uint8_t(c) < 32) c = ' ';
        }
        while (now.ends_with(' ')) now.pop_back();
    }
    std::lock_guard<std::mutex> lock(g_checked_mutex);
    if (now != g_this_wheel) {
        g_this_wheel = now;
        g_pushes = 0;
    }
    const bool checked = !now.empty() && now == g_checked;
    static int last = -1;
    if (last == int(checked)) return;
    last = int(checked);
    // (The default moves, not the setting: nothing writes it to rally.ini.)
    rex::cvar::SetDefault("wheel_force_feedback_updated_limit", checked ? "100" : "25");
    if (!now.empty())
        REXLOG_WARN("wheel: a race may use {} % of the wheel's force ({})", checked ? 100 : 25,
                    checked ? "tried: " + now : "not tried yet with this wheel and direction");
}

float SteeringOf(const WheelState& state) {
    const float turned = std::clamp(state.steering, -1.0f, 1.0f) * state.rotation_degrees / kWheelOfTheGame;
    return std::clamp(turned, -1.0f, 1.0f);
}

}  // namespace

void AfterGetState(PPCContext& ctx, uint8_t* base, uint32_t user, uint32_t state_ea) {
    if (user != rex::input::kWheelUserIndex || state_ea == 0) return;
    RunPlugScript();
    RunFocusScript();
    const bool driving = g_reads_since_step.fetch_add(1) < kDrivingReads;
    rex::input::InputSystem* input = Input();
    WheelState state;
    // At every read: the SDK's wheel does its own upkeep in this call.
    const bool there = input != nullptr && input->GetWheelState(user, &state) == 0;
    const bool wheel = Awake(input, there ? &state : nullptr, driving);
    FollowChecked(input, there);   // the test pushes can be played before it was ever used

    // X_INPUT_STATE, big-endian: buttons u16 @4, triggers u8 @6 @7, left stick X s16 @8.
    uint8_t* const pad = base + state_ea + 4;
    if (wheel && state.simulated && ctx.r3.u32 == 0) {
        const int16_t stick = int16_t(uint16_t((pad[4] << 8) | pad[5]));
        state.steering = float(stick) / 32767.0f * kWheelOfTheGame / state.rotation_degrees;
        state.accelerator = float(pad[3]) / 255.0f;
        state.brake = float(pad[2]) / 255.0f;
        if (Probe() == 2) {
            state.steering = 0.27f * float(std::sin(Seconds() * 1.2)) * kWheelOfTheGame / state.rotation_degrees;
            state.accelerator = 1.0f;
            state.brake = 0.0f;
        }
    }
    const bool menu = pmenu::rexglue::InputClaimed(), front = InFront();
    static bool has_the_car = false;   // (g_has_the_car: for the race's steps)
    if (!wheel) has_the_car = false;
    else if (driving && !menu && front) has_the_car = MovedInThisRace(input, state);
    else if (g_new_race.load()) has_the_car = false;
    g_has_the_car.store(has_the_car);
    HoldForces(input, there && (menu || !front || !has_the_car));
    g_lever.store(has_the_car && !menu && front && state.has_h_shifter ? state.gear : 0);
    if (ctx.r3.u32 != 0) return;
    if (HasToLookAgain(base, wheel)) {
        static double said_at = -1.0;
        if (Seconds() - said_at > 0.5) {
            REXLOG_WARN("wheel: a steering wheel has {}: the game is told that player 1's controller is not connected, "
                        "so that it looks at it again",
                        wheel ? "appeared" : "gone");
        }
        said_at = Seconds();
        std::memset(base + state_ea, 0, 16);
        ctx.r3.u64 = 0x48F;   // ERROR_DEVICE_NOT_CONNECTED
        return;
    }
    // Only while driving: in the menus, the pause menu too, a wheel that rests off its
    // centre would move the cursor (the game has next to no dead zone for one) and
    // the accelerator would choose what it is on. The wheel's D-pad and buttons do
    // that. From its first movement in a race the wheel alone steers and has the
    // pedals (as in daytona_recomp); the pad's and the keyboard's buttons go on.
    // The triggers are "A" and "X" in the menus with the wheel's layout, whoever pulls
    // them; the keyboard's Up and Down are bound to them as well as to the stick. So
    // there are none in the menus.
    if (wheel && !driving) pad[2] = pad[3] = 0;
    if (wheel && driving && !has_the_car) {
        // The pad drives, but with the wheel's layout, which has none of the dead zone
        // the game gives a pad (a fifth): a stick that rests off its centre would steer.
        const float stick = float(int16_t(uint16_t((pad[4] << 8) | pad[5]))) / 32767.0f;
        const float zone = rl_stick::DeadZone();
        const float past = std::clamp((std::abs(stick) - zone) / (1.0f - zone), 0.0f, 1.0f);
        Store16(pad + 4, uint16_t(int16_t(std::lround(std::copysign(past, stick) * 32767.0f))));
    }
    if (!has_the_car || !driving) return;
    if (!front) {   // SDL no longer says where the wheel is: it is let go
        state = WheelState{};
        state.rotation_degrees = kWheelOfTheGame;
    }
    const float steering = SteeringOf(state);
    Store16(pad + 4, uint16_t(int16_t(std::lround(steering * 32767.0f))));
    pad[3] = uint8_t(std::lround(std::clamp(state.accelerator, 0.0f, 1.0f) * 255.0f));
    pad[2] = uint8_t(std::lround(std::clamp(state.brake, 0.0f, 1.0f) * 255.0f));
    uint16_t buttons = uint16_t((pad[0] << 8) | pad[1]);
    if (state.shift_up) buttons |= 0x0200;     // RB
    if (state.shift_down) buttons |= 0x0100;   // LB
    Store16(pad, buttons);
    LogGiven(steering, state);
}

void SetChecked(const std::string& what) {
    std::lock_guard<std::mutex> lock(g_checked_mutex);
    g_checked = what;
}

std::string ThisWheel() {
    std::lock_guard<std::mutex> lock(g_checked_mutex);
    return g_this_wheel;
}

bool Checked() {
    std::lock_guard<std::mutex> lock(g_checked_mutex);
    return !g_this_wheel.empty() && g_this_wheel == g_checked;
}

bool PushesPlayed() {
    std::lock_guard<std::mutex> lock(g_checked_mutex);
    return g_pushes == 3;
}

void SetFocused(bool focused) {
    if (g_focused.exchange(focused) != focused && Input() != nullptr) {
        REXLOG_WARN("wheel: the window {}", focused ? "is in front" : "is not in front: no force, and the wheel at rest");
    }
}

void StopForces() {
    if (rex::input::InputSystem* input = Input()) input->StopForcesForExit();
}

void PrepareProbe() {
    if (Probe() == 0) return;
    rex::cvar::SetFlagByName("wheel", "true");
    rex::cvar::SetFlagByName("wheel_dry_run", "true");
    REXLOG_WARN("RL_WHEEL_PROBE: player 1 is told to have a wheel; there is none, and forces are only logged");
}

namespace {

// Which of the game's players this is, if a person drives it here; else -1.
int LocalPlayer(const uint8_t* base, uint32_t player) {
    const uint32_t index = (player - kPlayers) / kPlayerSize;
    if (player < kPlayers || index >= kPlayerCount || player != kPlayers + index * kPlayerSize) return -1;
    const uint32_t driver = Follow(base, player + 800);   // as sub_826AA3C8, which picks this player's device
    const uint32_t kind = Follow(base, driver + 16);
    return driver != 0 && (kind == 1 || kind == 3) && Follow(base, driver + 20) == 0 ? int(index) : -1;
}

// Before the game looks at a car's two shift bytes. An H-pattern lever has a gear
// for every place and the game only knows "one up" and "one down": it is asked for
// one step at a time until the gearbox is in the lever's gear. With the automatic
// gearbox (bit 0x20000000 of the model's flags) and with the lever in neutral the
// car's own gear stays, and the paddles work.
void Shift(uint8_t* base, uint32_t model, uint32_t car, bool with_wheel) {
    const uint32_t gearbox = Follow(base, Follow(base, Follow(base, model + 4) + 4) + 24);
    if (gearbox == 0 || !rl_guest_mem::Readable(gearbox, 32) || !rl_guest_mem::Readable(car + 7168, 131)) return;
    const uint32_t gear = Load(base, gearbox + 8), next = Load(base, gearbox + 12), count = Load(base, gearbox + 28);
    const bool automatic = (Load(base, car + 7168) & 0x20000000u) != 0;
    if (LogOn()) {
        static std::atomic<uint32_t> last{~0u};
        const uint32_t now = gear | (next << 8) | (count << 16) | (automatic ? 1u << 24 : 0u);
        if (last.exchange(now) != now) {
            REXLOG_WARN("wheel: the car's gear {} -> {} of {} (0 = reverse, 2 = first){}", gear, next, count,
                        automatic ? ", automatic" : "");
        }
    }
    const uint32_t lever = g_lever.load();
    if (!with_wheel || lever == 0 || automatic || count < 3 || count > 16 || gear >= count) return;
    const uint32_t want = std::min(lever + 1, count - 1);
    base[car + 7297] = next == gear && gear < want ? 1 : 0;
    base[car + 7298] = next == gear && gear > want ? 1 : 0;
}

}  // namespace

// (Player 1 always has the first pad here. The game would take another one, but it asks
// for a signed-in profile first, and the SDK signs in the first user only: Start on the
// second pad ends at "A gamer profile is required to play", RL_AUTOPILOT_USER=1. Should
// that change, the pad's number is at +112 of the entry kActiveDevice is +52 of.)
uint32_t PadOfPlayer1(const uint8_t* base, uint32_t driver, uint32_t actions) {
    const uint32_t player = Follow(base, driver + 4), record = g_record.load();
    if (record == 0 || player != kPlayers || actions != player + 8 || LocalPlayer(base, player) != 0) return 0;
    if (Follow(base, kActiveDevice) != 0) return 0;   // the wheel's place, and its layout
    const uint32_t layout = Follow(base, kLayouts + 4 * Follow(base, kActiveDevice - 4));
    return layout <= 1 && rl_guest_mem::Readable(record, kRecordSize) && rl_guest_mem::Readable(actions, 360) ? record : 0;
}

bool DrivenHere(const uint8_t* base, uint32_t car) {
    const uint32_t player = Follow(base, car + 2012);
    return LocalPlayer(base, player) >= 0 && Follow(base, player + 4) == car;
}

}  // namespace rl_wheel

// A pad has connected (manager, its record, user).
REX_HOOK_RAW(sub_8259D0F0) {
    using namespace rl_wheel;
    const uint32_t record = ctx.r4.u32, user = ctx.r5.u32;
    __imp__sub_8259D0F0(ctx, base);
    if (user != rex::input::kWheelUserIndex || !rl_guest_mem::Readable(record, kRecordSize)) return;
    g_record.store(record);
    const uint32_t kind = Load(base, record + kKind);
    static std::atomic<uint32_t> last{0};
    if (last.exchange(kind) != kind || kind == kKindWheel) {
        REXLOG_WARN("wheel: the game takes player 1's controller for a {}{}{}",
                    kind == kKindWheel ? "steering wheel" : "gamepad",
                    Load(base, record + kHasForces) != 0 ? ", with force feedback" : "",
                    Load(base, record + kReady) == 0 ? "; its set-up did not finish, the game tries again" : "");
    }
}

// XInputGetCapabilities(user, flags, capabilities): a wheel nobody has used is not
// mentioned. SubType u8 @1 (2 = wheel, 1 = gamepad), flags u16 @2 (1 = forces).
REX_HOOK_RAW(sub_824F4C60) {
    const uint32_t user = ctx.r3.u32, caps = ctx.r5.u32;
    __imp__sub_824F4C60(ctx, base);
    if (ctx.r3.u32 != 0 || user != rex::input::kWheelUserIndex || rl_wheel::g_awake.load() || caps == 0) return;
    if (base[caps + 1] == 2) {
        base[caps + 1] = 1;
        base[caps + 3] &= uint8_t(~1u);
    }
}

// A car is set up for a player: a new race (car, player's number).
REX_HOOK_RAW(sub_826E45F0) {
    if (ctx.r4.u32 == 0) rl_wheel::g_new_race.store(true);
    __imp__sub_826E45F0(ctx, base);
}

// The shift bytes of one car (model = car + 2124, player), once a step.
REX_HOOK_RAW(sub_826E3C30) {
    using namespace rl_wheel;
    const uint32_t model = ctx.r3.u32, player = ctx.r4.u32;
    if (const int index = LocalPlayer(base, player); index >= 0) {
        const uint32_t car = Follow(base, player + 4);
        if (car != 0 && car + 2124 == model) {
            const uint32_t device = Follow(base, kActiveDevice + uint32_t(index) * kActiveSize);
            if (index == 0 || device == 1) g_reads_since_step.store(0);
            const uint32_t steering_model = Follow(base, car + 2132);
            if (device == 1) {
                // While the pad still drives, as a pad does: in steps, not at once.
                const uint32_t want = g_has_the_car.load() ? 1 : 0;
                if (steering_model <= 1 && steering_model != want) {
                    const uint32_t v = std::byteswap(want);
                    std::memcpy(base + car + 2132, &v, 4);
                    REXLOG_WARN("wheel: player {}'s car steers as with a {} from now on", index + 1, want ? "wheel" : "gamepad");
                }
            } else if (device == 0 && steering_model == 1) {
                PPCContext call = ctx;   // the game's own choice, made once more: sub_826E45F0(car, player's number)
                call.r3.u64 = car;
                call.r4.u64 = uint64_t(index);
                __imp__sub_826E45F0(call, base);
                REXLOG_WARN("wheel: player {}'s car steers as with a {} from now on (steering model {})", index + 1,
                            "gamepad", Follow(base, car + 2132));
            }
            if (index == 0 || device == 1) Shift(base, model, car, device == 1);
        }
    }
    __imp__sub_826E3C30(ctx, base);
}

// Updates the one effect of a pad (manager, user, effect, its new values). The
// game clears the effect's overlapped (7 words at the record +68, 28 bytes for each
// effect; the event is the fourth) and puts a new event in, without closing the one
// before: one lost at every step of a race. Closed here, unless a call that uses it
// is still on its way (first word 997).
REX_HOOK_RAW(sub_8259D7C0) {
    using namespace rl_wheel;
    const uint32_t user = ctx.r4.u32 & 0xFF, effect = ctx.r5.u32;
    if (user < 4 && effect < 2) {
        const uint32_t overlapped = ctx.r3.u32 + 72 + user * kRecordSize + 68 + effect * 28;
        if (rl_guest_mem::Readable(overlapped, 28) && Load(base, overlapped) != 997) {
            if (const uint32_t event = Load(base, overlapped + 12); event != 0) {
                std::memset(base + overlapped + 12, 0, 4);
                REX_KERNEL_OBJECTS()->ReleaseHandle(event);
            }
        }
    }
    __imp__sub_8259D7C0(ctx, base);
}

// Rumble (manager, user, two motors as words, 0 to 65535), at every step of a race.
// For a wheel with forces the game sends it by another library call, which takes it
// times 100 and keeps the low half of that, and asks the system each time how much
// the player wants, a call the SDK answers with nothing but a line in the log. So a
// wheel's goes to the SDK from here, as it is. (Felt only with the SDK's
// wheel_force_feedback_rumble above 0, which nothing here sets. The pause sends its
// own "none" the game's way, sub_8259DFF0.)
REX_HOOK_RAW(sub_8259CB60) {
    using namespace rl_wheel;
    const uint32_t user = ctx.r4.u32 & 0xFF, motors = ctx.r5.u32;
    const uint32_t record = ctx.r3.u32 + 72 + user * kRecordSize;
    const bool wheel = user == rex::input::kWheelUserIndex && rl_guest_mem::Readable(record, kRecordSize) &&
                       rl_guest_mem::Readable(motors, 8) && Load(base, record + 2464) != 0 &&
                       Load(base, record + kHasForces) != 0;
    if (!wheel) {
        __imp__sub_8259CB60(ctx, base);
        return;
    }
    const bool has_motors = Load(base, record + 2452) != 0;   // the game's own condition
    const auto motor = [&](uint32_t at) {
        return has_motors ? uint16_t(std::min(Load(base, motors + at), 65535u)) : uint16_t(0);
    };
    if (rex::input::InputSystem* input = Input()) input->WheelFFSetRumble(user, motor(0), motor(4));
}
