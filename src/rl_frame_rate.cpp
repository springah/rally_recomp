// SEGA Rally Online Arcade -- the frame rate setting ([Display] refresh_rate, rl_frame_rate.h).
//
// How the game paces itself (docs/NOTES_native_renderer_plan.md, "Game speed"):
//   * The D3D library's Swap lets one picture through every `interval` vblanks.
//     The interval is a word in the device structure (+13872) that the game
//     sets with D3DDevice_SetRenderState_PresentInterval: 1 at the title and in
//     the menus, 2 when a race starts.
//   * The race world is stepped by a 16 ms timer thread, not by the pictures,
//     and the frame routine measures real time and draws each picture part of
//     the way between two steps.
// So more pictures need two things only: interval 1 where the game asked for 2,
// and, above 60, a faster vblank tick from the native renderer's plugin (its
// plume_vblank_hz setting). Measured 2026-12-22: with the tick at 120 the boot
// screens, the menus and the race clock keep the times they have at 60.
//
// One thing in the frame routine moves by a fixed amount each time it is
// called, not by time: sub_826C39A0, a list of sprites that belongs to player 0
// (its size follows the car's speed). It is called at the game's own rate here
// however many pictures are drawn, so it does not run fast.
//
// RL_FORCE_INTERVAL=<n> is the older test switch: that interval, always.

#include "rl_frame_rate.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <string>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#if defined(__linux__)
#include <SDL3/SDL_video.h>
#endif

#include "rally_init.h"

namespace rl_frame_rate {
namespace {

std::atomic<int> g_setting{0};          // 0 = the game's own, -1 = the display's rate, else pictures per second
std::atomic<int> g_display_hz{0};       // 0 = not known
std::atomic<uint32_t> g_game_interval{0};   // what the game last asked for; 0 = nothing seen yet
std::atomic<void*> g_window{nullptr};
int g_vblank_hz = 60;                   // what the plugin was last told (the game's thread)
int g_logged_rate = -2;

uint32_t ForcedInterval() {
    static const uint32_t forced = [] {
        const char* p = std::getenv("RL_FORCE_INTERVAL");
        const uint32_t n = p != nullptr ? uint32_t(std::strtoul(p, nullptr, 10)) : 0u;
        return n >= 1 && n <= 4 ? n : 0u;
    }();
    return forced;
}

void SyncVblankRate(int hz) {
    if (hz == g_vblank_hz) return;
    g_vblank_hz = hz;
    rex::cvar::SetFlagByNameOrDefer("plume_vblank_hz", std::to_string(hz));
}

}  // namespace

bool Set(std::string_view text) {
    std::string t(text);
    while (!t.empty() && (t.back() == ' ' || t.back() == '\t')) t.pop_back();
    size_t lead = 0;
    while (lead < t.size() && (t[lead] == ' ' || t[lead] == '\t')) ++lead;
    t.erase(0, lead);
    for (char& c : t) c = char(std::tolower(static_cast<unsigned char>(c)));
    if (t == "game" || t == "30") {
        g_setting.store(0);
        return true;
    }
    if (t == "display") {
        g_setting.store(-1);
        return true;
    }
    char* end = nullptr;
    const long n = std::strtol(t.c_str(), &end, 10);
    if (t.empty() || end == nullptr || *end != '\0' || n < 60 || n > 480) return false;
    g_setting.store(int(n));
    return true;
}

std::string Setting() {
    const int s = g_setting.load();
    if (s == 0) return "game";
    if (s < 0) return "display";
    return std::to_string(s);
}

int MonitorCount() {
    int count = 0;
#if defined(_WIN32)
    count = GetSystemMetrics(SM_CMONITORS);
#elif defined(__linux__)
    if (SDL_DisplayID* displays = SDL_GetDisplays(&count)) SDL_free(displays);
#endif
    return count;
}

void ReadDisplayRate(void* native_window) {
    double hz = 0.0;
    if (native_window != nullptr) g_window.store(native_window);
#if defined(_WIN32)
    if (void* window = g_window.load()) {
        MONITORINFOEXW info{};
        info.cbSize = sizeof(info);
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        const HMONITOR monitor = MonitorFromWindow(static_cast<HWND>(window), MONITOR_DEFAULTTONEAREST);
        if (monitor != nullptr && GetMonitorInfoW(monitor, &info) &&
            EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode)) {
            hz = static_cast<double>(mode.dmDisplayFrequency);
        }
    }
#elif defined(__linux__)
    // The SDK's window is an SDL window and this process has one.
    int count = 0;
    if (SDL_Window** windows = SDL_GetWindows(&count)) {
        if (count > 0) {
            if (const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(windows[0]))) {
                hz = static_cast<double>(mode->refresh_rate);
            }
        }
        SDL_free(windows);
    }
#endif
    // 0 and 1 are how a driver says "the default"; nothing real is below 24.
    const int rounded = hz >= 24.0 && hz <= 1000.0 ? static_cast<int>(std::lround(hz)) : 0;
    // In the middle of a change of display the answer can be "not known" for a
    // moment; the last known rate is kept then.
    if (rounded == 0 && g_display_hz.load() != 0) return;
    if (rounded != g_display_hz.exchange(rounded)) {
        REXLOG_WARN("frame rate: the display the window is on shows {} pictures a second", rounded);
    }
}

int DisplayRate() { return g_display_hz.load(); }

int Rate() {
    const int s = g_setting.load();
    if (s == 0) return 0;
    if (s > 0) return std::clamp(s, 60, 480);
    const int display = g_display_hz.load();
    return display >= 60 ? std::min(display, 480) : 60;
}

void GameSetsInterval(uint32_t value, uint32_t lr) {
    // The library's own reset of the render states (sub_821954F8) reads the
    // word back and sets it again: that is this file's value, not the game's.
    if (lr == 0x8219563C) return;
    if (value >= 1 && value <= 4) g_game_interval.store(value);
}

void BeforeSwap(uint8_t* device) {
    static uint32_t swaps = 0;
    if ((++swaps % 600) == 0) ReadDisplayRate(nullptr);

    const int rate = Rate();
    const uint32_t game = g_game_interval.load();
    uint32_t want = game;
    if (rate != 0 && game == 2) want = 1;
    if (const uint32_t forced = ForcedInterval()) want = forced;
    if (want != 0 && device != nullptr) {
        uint8_t* word = device + 13872;
        word[0] = word[1] = word[2] = 0;
        word[3] = uint8_t(want);
    }
    SyncVblankRate(rate > 60 ? rate : 60);

    if (rate != g_logged_rate) {
        g_logged_rate = rate;
        if (rate == 0) {
            REXLOG_WARN("frame rate: the game's own (60 in the menus, 30 in a race)");
        } else {
            REXLOG_WARN("frame rate: {} pictures a second (rally.ini refresh_rate = {})", rate, Setting());
        }
    }
}

namespace {

// True when the per-call sprite list is due a step at the game's own rate.
bool SpriteStepDue() {
    using clock = std::chrono::steady_clock;
    static clock::time_point last = clock::now();
    static double owed_ms = 0.0;
    const uint32_t game = g_game_interval.load();
    if (Rate() == 0 && ForcedInterval() == 0) {
        last = clock::now();
        owed_ms = 0.0;
        return true;
    }
    const double period_ms = double(game == 0 ? 1u : game) * (1000.0 / 60.0);
    const clock::time_point now = clock::now();
    owed_ms += std::chrono::duration<double, std::milli>(now - last).count();
    last = now;
    if (owed_ms + 0.5 < period_ms) return false;
    owed_ms -= period_ms;
    if (owed_ms > period_ms) owed_ms = 0.0;   // pictures slower than the game's rate: one step each
    return true;
}

}  // namespace
}  // namespace rl_frame_rate

REX_HOOK_RAW(sub_826C39A0) {
    static const bool always = std::getenv("RL_SPRITES_EVERY_PICTURE") != nullptr;
    if (always || rl_frame_rate::SpriteStepDue()) __imp__sub_826C39A0(ctx, base);
}
