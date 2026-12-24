// SEGA Rally Online Arcade -- RL_AUTOPILOT_SCRIPT: scripted pad presses for an
// unattended run. A TEST SWITCH (daytona_recomp's dt_autopilot, cut down).
//
// Key presses sent to the window need it in front, which a run on a desktop
// somebody is using cannot count on. This adds the presses where the game reads
// its pad instead: the answer of its XInputGetState for user 0, on a clock that
// starts at the first poll.
//
//   RL_AUTOPILOT_SCRIPT="25:Start 30:A 34:Down 35:A 90:Drive"
//
// Each entry is seconds:Button (Up Down Left Right Start Back LB RB A B X Y),
// held for a quarter of a second. Drive holds the right trigger from that time
// on, with a slow weave on the left stick (until a steering wheel is moved in the
// race: rl_wheel.cpp); "80:Stick=0.35" holds the stick there instead, from then on
// (-1 left .. 1 right). With no pad and no keyboard driver
// answering for user 0, the script's pad is reported as connected.
// RL_AUTOPILOT_USER=1 (to 3): the script has the second pad (to the fourth) instead.

#include "rally_init.h"
#include "rl_pause.h"
#include "rl_wheel.h"

#include <rex/hook.h>
#include <rex/logging.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace rl_autopilot {
namespace {

struct Step {
    double at;
    uint16_t buttons;
};
struct Script {
    bool on = false;
    std::vector<Step> steps;
    double drive_at = -1.0;
    std::vector<std::pair<double, double>> stick;   // from this second on, held there (-1 .. 1)
};

constexpr struct {
    std::string_view name;
    uint16_t mask;
} kButtons[] = {
    {"Up", 0x0001},    {"Down", 0x0002}, {"Left", 0x0004}, {"Right", 0x0008},
    {"Start", 0x0010}, {"Back", 0x0020}, {"LB", 0x0100},   {"RB", 0x0200},
    {"A", 0x1000},     {"B", 0x2000},    {"X", 0x4000},    {"Y", 0x8000},
};

const char* ButtonName(uint16_t mask) {
    for (const auto& b : kButtons) {
        if (b.mask == mask) return b.name.data();  // literals: null-terminated
    }
    return "?";
}

Script ParseScript() {
    Script script;
    const char* v = std::getenv("RL_AUTOPILOT_SCRIPT");
    if (!v || !*v) return script;
    script.on = true;
    std::string_view text(v);
    while (!text.empty()) {
        const size_t space = text.find(' ');
        const std::string_view token = text.substr(0, space);
        text = space == std::string_view::npos ? std::string_view{} : text.substr(space + 1);
        const size_t colon = token.find(':');
        if (colon == std::string_view::npos) continue;
        const double at = std::atof(std::string(token.substr(0, colon)).c_str());
        const std::string_view what = token.substr(colon + 1);
        if (what == "Drive") {
            script.drive_at = at;
            continue;
        }
        if (what.starts_with("Stick=")) {
            script.stick.emplace_back(at, std::atof(std::string(what.substr(6)).c_str()));
            continue;
        }
        bool known = false;
        for (const auto& b : kButtons) {
            if (b.name == what) {
                script.steps.push_back({at, b.mask});
                known = true;
            }
        }
        if (!known) REXLOG_WARN("autopilot: RL_AUTOPILOT_SCRIPT has no button named {}", what);
    }
    REXLOG_WARN("autopilot: {} scripted presses from RL_AUTOPILOT_SCRIPT", script.steps.size());
    return script;
}

const Script& TheScript() {
    static const Script script = ParseScript();
    return script;
}

// After the game's XInputGetState(user, state) returned. X_INPUT_STATE in guest
// memory, big-endian: packet number u32 @0, buttons u16 @4, left trigger u8 @6,
// right trigger u8 @7, left stick X s16 @8; 16 bytes in all.
void AfterGetState(PPCContext& ctx, uint8_t* base, uint32_t user, uint32_t state_ea) {
    const Script& script = TheScript();
    static const uint32_t whose = [] {
        const char* v = std::getenv("RL_AUTOPILOT_USER");
        return v != nullptr ? uint32_t(std::atoi(v)) & 3 : 0;
    }();
    if (!script.on || user != whose || state_ea == 0) return;
    if (ctx.r3.u32 != 0) {
        // Nothing answered for this user: report the script's pad, at rest.
        std::memset(base + state_ea, 0, 16);
        ctx.r3.u64 = 0;
    }
    using clock = std::chrono::steady_clock;
    static const clock::time_point t0 = clock::now();
    const double t = std::chrono::duration<double>(clock::now() - t0).count();

    uint16_t press = 0;
    for (const Step& s : script.steps) {
        if (t >= s.at && t < s.at + 0.25) press = s.buttons;
    }
    const bool driving = script.drive_at >= 0.0 && t >= script.drive_at;

    static std::atomic<uint32_t> phase{0};
    static std::atomic<uint16_t> last_press{0};
    if (last_press.exchange(press) != press) {
        phase.fetch_add(1);
        if (press) REXLOG_WARN("autopilot: {} at {:.1f} s", ButtonName(press), t);
    }
    static std::atomic<bool> said_drive{false};
    if (driving && !said_drive.exchange(true)) {
        REXLOG_WARN("autopilot: driving from {:.1f} s (right trigger held, slow weave)", t);
    }

    uint16_t buttons;
    std::memcpy(&buttons, base + state_ea + 4, 2);
    buttons = std::byteswap(static_cast<uint16_t>(std::byteswap(buttons) | press));
    std::memcpy(base + state_ea + 4, &buttons, 2);

    // The game may only parse a state whose packet number changed, so every
    // injected change moves it.
    uint32_t bump = phase.load();
    if (driving) {
        base[state_ea + 7] = 255;
        int16_t stick = static_cast<int16_t>(9000.0 * std::sin(t * 1.2));
        for (const auto& [from, held] : script.stick) {
            if (t >= from) stick = static_cast<int16_t>(32767.0 * std::clamp(held, -1.0, 1.0));
        }
        const uint16_t be_stick = std::byteswap(static_cast<uint16_t>(stick));
        std::memcpy(base + state_ea + 8, &be_stick, 2);
        bump += static_cast<uint32_t>(t * 60.0);  // the stick moves every frame
    }
    uint32_t packet;
    std::memcpy(&packet, base + state_ea, 4);
    packet = std::byteswap(std::byteswap(packet) + 0x01000000u + bump);
    std::memcpy(base + state_ea, &packet, 4);
}

}  // namespace
}  // namespace rl_autopilot

// The game's XInputGetState(user, state): `mr r5,r4; li r4,1; b XamInputGetState`.
REX_HOOK_RAW(sub_824F4C70) {
    const uint32_t user = ctx.r3.u32;
    const uint32_t state_ea = ctx.r4.u32;
    __imp__sub_824F4C70(ctx, base);
    rl_autopilot::AfterGetState(ctx, base, user, state_ea);
    rl_wheel::AfterGetState(ctx, base, user, state_ea);
    // Paused (rl_pause.h): a pad at rest; after a pause, the release rule. Only
    // when it answered (r3 == 0). After the scripted presses, so a test run's
    // pad goes through it as a real one does.
    if (ctx.r3.u32 == 0) rl_pause::FilterPad(base, user, state_ea);
}
