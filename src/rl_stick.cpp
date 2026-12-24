// SEGA Rally Online Arcade -- the pad's left stick as steering: dead zone and speed.
// daytona_recomp's dt_stick.cpp for this game, with the same keys and words.
//
// What the game does with the stick by itself (read from the recompiled code and
// measured with the stick log, 2026-12-24):
//
//   * The pad update (sub_8259E078) makes two bytes of the stick's left and right
//     in the pad's record, 0..255 (+419, +420).
//   * sub_8279BBC8 makes 90 actions of the pad. In a gamepad's two layouts (0, 1)
//     everything under 50 of the 255 is dropped, a DEAD ZONE of a fifth, and the
//     rest stretched back over 0..255. Actions 34 and 35 are the stick's steering;
//     the menus have actions of their own.
//   * sub_826FDEB0 makes the car's control bytes of the actions, once a step.
//   * sub_826E30F0 steers: the target is the byte / 255 x the most the car steers at
//     its speed, and the steering it holds moves toward the target by a limited step
//     (SPEED). A wheel has a steering function of its own and does not go there.
//
// The target is a straight line: half the stick is half the steering. Daytona's game
// squares it, and its third row, "Stick response", chooses how much of that to take
// off, down to a straight line. There is nothing to take off here, so this port does
// not have that row or its key.
//
//   stick_dead_zone   the two actions are made again from the pad's bytes for the
//                     time of sub_826FDEB0;
//   stick_speed       the step the game took is made longer or shorter, never past
//                     the target.
//
// At their defaults nothing is written and nothing is changed. The steering keys are
// the stick, to the game: held, they are full lock whatever the dead zone.

#include "rl_stick.h"

#include "rally_init.h"
#include "rl_guest_mem.h"
#include "rl_wheel.h"

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

REXCVAR_DEFINE_INT32(stick_dead_zone, 20, "Input",
                     "Stick steering: the part of the stick's travel around the centre that does "
                     "nothing, in percent (20 is the game's own)")
    .range(0, 30);
REXCVAR_DEFINE_STRING(stick_speed, "game", "Input",
                      "Stick steering: how fast the steering follows the stick. game = the game's "
                      "own")
    .allowed({"slower", "game", "faster", "fastest"});
REXCVAR_DEFINE_BOOL(stick_log, false, "Input",
                    "Log what the game makes of the stick, and what the stick settings did with it "
                    "(for a report; also RL_STICK_LOG=1)");

namespace rl_stick {
namespace {

constexpr int kGameDeadZone = 20;
constexpr uint32_t kSteerLeft = 34, kSteerRight = 35;   // actions, one word each: the value in the top 15 bits
constexpr uint32_t kStickLeft = 419, kStickRight = 420;   // bytes of a pad's record

// What the game's thread reads. A string must not be read there while the settings
// menu writes it on the render thread.
std::atomic<int> g_dead_zone{kGameDeadZone};
std::atomic<float> g_speed{1.0f};

float SpeedFactor(std::string_view name) {
  if (name == "slower") return 0.6f;
  if (name == "faster") return 1.6f;
  if (name == "fastest") return 3.0f;
  return 1.0f;
}

bool LogOn() {
  static const bool env = std::getenv("RL_STICK_LOG") != nullptr;
  return env || REXCVAR_GET(stick_log);
}

// Every 20th step; RL_STICK_LOG=2 every one.
bool ThisStep(std::atomic<uint32_t>& calls) {
  static const char* const env = std::getenv("RL_STICK_LOG");
  static const uint32_t every = env != nullptr && std::atoi(env) == 2 ? 1 : 20;
  return calls.fetch_add(1) % every == 0;
}

uint32_t Load(const uint8_t* base, uint32_t ea) {
  uint32_t v;
  std::memcpy(&v, base + ea, 4);
  return std::byteswap(v);
}
void Store(uint8_t* base, uint32_t ea, uint32_t v) {
  v = std::byteswap(v);
  std::memcpy(base + ea, &v, 4);
}
float LoadF32(const uint8_t* base, uint32_t ea) { return std::bit_cast<float>(Load(base, ea)); }

// The game's own sum (sub_8279BBC8) with another dead zone.
uint32_t PastDeadZone(uint32_t raw, int percent) {
  const uint32_t zone = uint32_t(percent * 255 + 50) / 100;
  return raw < zone ? 0 : (raw - zone) * 255 / (255 - zone);
}

uint32_t WithValue(uint32_t action, uint32_t value) { return (action & 0x1FFFFu) | (value << 17); }

void Say(int dead_zone, float speed) {
  REXLOG_WARN("stick: dead zone {} % (the game's is {}), steering speed x {:.1f}", dead_zone, kGameDeadZone, speed);
}

}  // namespace

float DeadZone() { return float(g_dead_zone.load()) / 100.0f; }

void Start() {
  g_dead_zone.store(std::clamp(REXCVAR_GET(stick_dead_zone), 0, 30));
  g_speed.store(SpeedFactor(REXCVAR_GET(stick_speed)));
  if (g_dead_zone.load() != kGameDeadZone || g_speed.load() != 1.0f) Say(g_dead_zone.load(), g_speed.load());
  rex::cvar::RegisterChangeCallback("stick_dead_zone", [](std::string_view, std::string_view value) {
    const int now = std::clamp(std::atoi(std::string(value).c_str()), 0, 30);
    if (g_dead_zone.exchange(now) != now) Say(now, g_speed.load());
  });
  rex::cvar::RegisterChangeCallback("stick_speed", [](std::string_view, std::string_view value) {
    const float now = SpeedFactor(value);
    if (g_speed.exchange(now) != now) Say(g_dead_zone.load(), now);
  });
}

}  // namespace rl_stick

// (a person's driver, .., the 90 actions) -> the car's control bytes.
REX_HOOK_RAW(sub_826FDEB0) {
  using namespace rl_stick;
  const uint32_t actions = ctx.r5.u32, left = actions + kSteerLeft * 4, right = actions + kSteerRight * 4;
  const uint32_t pad = rl_wheel::PadOfPlayer1(base, ctx.r3.u32, actions);
  if (pad == 0) {
    __imp__sub_826FDEB0(ctx, base);
    return;
  }
  const uint32_t raw_left = base[pad + kStickLeft], raw_right = base[pad + kStickRight];
  const uint32_t was_left = Load(base, left), was_right = Load(base, right);
  const int percent = g_dead_zone.load();
  const bool ours = percent != kGameDeadZone;
  if (ours) {
    Store(base, left, WithValue(was_left, PastDeadZone(raw_left, percent)));
    Store(base, right, WithValue(was_right, PastDeadZone(raw_right, percent)));
  }
  if (LogOn()) {
    static std::atomic<uint32_t> calls{0};
    if (ThisStep(calls)) {
      REXLOG_WARN("stick: at {:+} of 255 -> {:+} past a dead zone of {} % (the game's own: {:+})",
                  int(raw_right) - int(raw_left), int(Load(base, right) >> 17) - int(Load(base, left) >> 17), percent,
                  int(was_right >> 17) - int(was_left >> 17));
    }
  }
  __imp__sub_826FDEB0(ctx, base);
  if (ours) {   // the game goes on from its own values at the next read
    Store(base, left, was_left);
    Store(base, right, was_right);
  }
}

// (steering model = car + 2124, the car's control bytes, player's number): a gamepad's
// steering, once a step. The steering held is at +24, the most at this speed at +28.
REX_HOOK_RAW(sub_826E30F0) {
  using namespace rl_stick;
  const uint32_t model = ctx.r3.u32, control = ctx.r4.u32;
  const float speed = g_speed.load();
  const bool log = LogOn();
  if ((speed == 1.0f && !log) || !rl_wheel::DrivenHere(base, model - 2124)) {
    __imp__sub_826E30F0(ctx, base);
    return;
  }
  const float before = LoadF32(base, model + 24);
  const uint32_t left = base[control], right = base[control + 1];
  __imp__sub_826E30F0(ctx, base);
  const float game = LoadF32(base, model + 24), most = LoadF32(base, model + 28);
  // Where the game is heading, by its own sum, to stop a longer step there.
  const float target = left != 0 ? -(float(left) / 255.0f * most) : float(right) / 255.0f * most;
  const float lo = std::min(before, target), hi = std::max(before, target);
  float now = game;
  // Only a step that lies between the two is one we understand; anything else is left
  // exactly as the game made it.
  if (speed != 1.0f && game >= lo - 1e-4f && game <= hi + 1e-4f) {
    now = std::clamp(before + (game - before) * speed, lo, hi);
    Store(base, model + 24, std::bit_cast<uint32_t>(now));
  }
  if (log) {
    static std::atomic<uint32_t> calls{0};
    if (ThisStep(calls)) {
      REXLOG_WARN("stick: steering held {:+.4f} -> {:+.4f} (the game's own step ends at {:+.4f}), on the way to "
                  "{:+.4f}; the most at this speed {:.4f}",
                  before, now, game, target, most);
    }
  }
}
