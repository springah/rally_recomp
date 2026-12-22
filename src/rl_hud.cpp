// [Graphics] hud_position. See rl_hud.h.
//
// How the game makes its race HUD (traced 2026-12-22, RL_HUD_LOG=1). One
// function, sub_82697160, runs once a frame and calls one function for each
// element, a set of its own for each kind of race. What they make are quads in
// the pixels of a 1280x720 screen, and every quad goes through sub_820F8720
// (list, quad, texture), which copies it (80 bytes, the four corners' x and y
// first) to the end of a list. The lists are drawn later in the frame, after
// a division by the screen's size, and reach the renderer as the 2D that
// rl_plume.cpp keeps in the centre 16:9 block.
//
// So an element is known by the function that makes it, not by where it is.
// Those that belong to a side, in the races of one player (Championship and
// Quick Race, Time Attack, Classic):
//
//   sub_8268EF18  Total Time and Lap Time (left)
//   sub_8268DB38  Time Attack: the same and the lap list (left), and Ghost Time
//                 and Lap Record (right)
//   sub_826962A0  Position (right)
//   sub_8268F8B8  Lap (right)
//   sub_82696C08  the rev counter: dial, needle, gear, speed (right)
//
// While one of them runs, a quad that lies wholly in the left or the right
// third of the screen is marked, by moving its corners rl_hud::kMark screens
// out in the list, and the renderer takes the mark off and places it. Everything
// else stays in the middle: the course bar, the countdown, GO!, the turn arrow,
// messages, driver names (they belong to a car on the road), and all menus,
// which other functions make. The HUD of the races of two or more players is
// made by other functions again (sub_82696A88 its rev counter) and is not moved.
//
// The rev counter's ring, the bar that fills with the revs, is not such a quad:
// sub_82691F58 draws it by itself, and the renderer asks RingAtEdge.

#include "rl_hud.h"

#include "rally_init.h"
#include "rl_guest_mem.h"
#include "rl_plume.h"

#include <rex/hook.h>
#include <rex/logging.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace rl_hud {
namespace {

std::atomic<bool> g_edges{false};        // in force
std::atomic<bool> g_marks{false};        // was in force once
std::atomic<bool> g_dial_marked{false};  // the rev counter was last made at the edge

thread_local bool t_side_element = false;   // inside one of the functions above
thread_local bool t_ring = false;           // inside the ring's

std::optional<bool> Parse(std::string_view text) {
  std::string word;
  for (char c : text) {
    if (!std::isspace(static_cast<unsigned char>(c))) word += char(std::tolower(static_cast<unsigned char>(c)));
  }
  if (word == "edges" || word == "edge") return true;
  if (word == "centre" || word == "center") return false;
  return std::nullopt;
}

const char* Word(bool edges) { return edges ? "edges" : "centre"; }

void TakeUp(bool edges) {
  if (edges) g_marks.store(true);
  if (g_edges.exchange(edges) != edges) REXLOG_WARN("hud: hud_position = {}", Word(edges));
}

uint32_t LoadU32(const uint8_t* p) {
  uint32_t v;
  std::memcpy(&v, p, 4);
  return std::byteswap(v);
}
float LoadF32(const uint8_t* p) { return std::bit_cast<float>(LoadU32(p)); }
void StoreF32(uint8_t* p, float value) {
  const uint32_t v = std::byteswap(std::bit_cast<uint32_t>(value));
  std::memcpy(p, &v, 4);
}

// The quad at `quad` in the game's memory: marked for the side it lies on.
void Mark(uint8_t* quad) {
  float lo = 1e9f, hi = -1e9f;
  for (int corner = 0; corner < 4; ++corner) {
    const float x = LoadF32(quad + corner * 8);
    if (!(x > -4000.0f && x < 4000.0f)) return;
    lo = std::min(lo, x);
    hi = std::max(hi, x);
  }
  const float side = hi < 480.0f ? -1.0f : lo > 800.0f ? 1.0f : 0.0f;
  if (side == 0.0f) return;
  for (int corner = 0; corner < 4; ++corner) {
    uint8_t* x = quad + corner * 8;
    StoreF32(x, LoadF32(x) + side * kMark * 640.0f);
  }
}

// RL_HUD_LOG=1: each place in the game that adds a quad to a 2D list, once,
// with the quad's corners and the return addresses up the game's stack.
void Log(const PPCContext& ctx, const uint8_t* base) {
  static const bool on = std::getenv("RL_HUD_LOG") != nullptr;
  if (!on) return;
  std::string callers = fmt::format("{:08X}", uint32_t(ctx.lr));
  uint32_t sp = ctx.r1.u32;
  for (int depth = 0; depth < 6; ++depth) {
    const uint8_t* p = rl_guest_mem::Resolve(base, sp, 4);
    const uint32_t up = p != nullptr ? LoadU32(p) : 0;
    const uint8_t* r = up > sp ? rl_guest_mem::Resolve(base, up - 8, 4) : nullptr;
    if (r == nullptr) break;
    callers += fmt::format(" {:08X}", LoadU32(r));
    sp = up;
  }
  static thread_local std::set<std::string> seen;
  if (!seen.insert(callers).second) return;
  const uint8_t* q = rl_guest_mem::Resolve(base, ctx.r4.u32, 80);
  if (q == nullptr) return;
  std::string at;
  for (int corner = 0; corner < 4; ++corner) {
    at += fmt::format(" ({:.0f},{:.0f})", LoadF32(q + corner * 8), LoadF32(q + corner * 8 + 4));
  }
  REXLOG_WARN("hud: list {:08X}, quad{}, from {}", ctx.r3.u32, at, callers);
}

struct SideElement {
  bool before = t_side_element;
  // Not under the emulated renderer, which knows nothing of the mark.
  SideElement() { t_side_element = g_edges.load(std::memory_order_relaxed) && rl_plume::Enabled(); }
  ~SideElement() { t_side_element = before; }
};

}  // namespace

bool SetFromIni(const std::string* text) {
  const auto file = text != nullptr ? Parse(*text) : std::optional<bool>(false);
  const bool ok = file.has_value();
  bool edges = file.value_or(false);
  if (const char* v = std::getenv("RL_HUD_POSITION"); v != nullptr) edges = Parse(v).value_or(edges);
  g_edges.store(edges);
  if (edges) g_marks.store(true);
  return ok;
}

bool Pick(std::string_view text) {
  const auto edges = Parse(text);
  if (!edges) return false;
  TakeUp(*edges);
  return true;
}

std::string Setting() { return Word(g_edges.load()); }

void RunTest() {
  static const std::vector<std::pair<uint64_t, std::string>> steps = [] {
    std::vector<std::pair<uint64_t, std::string>> list;
    const char* v = std::getenv("RL_TEST_HUD_POSITION");
    const std::string text = v != nullptr ? v : "";
    for (size_t at = 0; at < text.size();) {
      const size_t comma = std::min(text.find(',', at), text.size());
      const std::string item = text.substr(at, comma - at);
      if (const size_t colon = item.find(':'); colon != std::string::npos) {
        list.emplace_back(std::strtoull(item.c_str(), nullptr, 10), item.substr(colon + 1));
      }
      at = comma + 1;
    }
    return list;
  }();
  static uint64_t swaps = 0;
  ++swaps;
  for (const auto& [at, word] : steps) {
    if (at == swaps && !Pick(word)) REXLOG_WARN("hud: RL_TEST_HUD_POSITION {} not understood", word);
  }
}

bool MarksPossible() { return g_marks.load(std::memory_order_relaxed); }

bool RingAtEdge() { return t_ring && g_dial_marked.load(std::memory_order_relaxed); }

}  // namespace rl_hud

// The element functions (the list at the top).
REX_HOOK_RAW(sub_8268EF18) {
  const rl_hud::SideElement side;
  __imp__sub_8268EF18(ctx, base);
}
REX_HOOK_RAW(sub_8268DB38) {
  const rl_hud::SideElement side;
  __imp__sub_8268DB38(ctx, base);
}
REX_HOOK_RAW(sub_826962A0) {
  const rl_hud::SideElement side;
  __imp__sub_826962A0(ctx, base);
}
REX_HOOK_RAW(sub_8268F8B8) {
  const rl_hud::SideElement side;
  __imp__sub_8268F8B8(ctx, base);
}
REX_HOOK_RAW(sub_82696C08) {
  const rl_hud::SideElement side;
  rl_hud::g_dial_marked.store(rl_hud::t_side_element, std::memory_order_relaxed);
  __imp__sub_82696C08(ctx, base);
}
// The rev counter of the races of two or more players: not moved.
REX_HOOK_RAW(sub_82696A88) {
  rl_hud::g_dial_marked.store(false, std::memory_order_relaxed);
  __imp__sub_82696A88(ctx, base);
}
REX_HOOK_RAW(sub_82691F58) {
  rl_hud::t_ring = true;
  __imp__sub_82691F58(ctx, base);
  rl_hud::t_ring = false;
}

// A quad added to a 2D list: (list, quad, texture). The list has its number of
// quads at +8 and their memory at +12.
REX_HOOK_RAW(sub_820F8720) {
  rl_hud::Log(ctx, base);
  if (!rl_hud::t_side_element) {
    __imp__sub_820F8720(ctx, base);
    return;
  }
  const uint8_t* list = rl_guest_mem::Resolve(base, ctx.r3.u32, 16);
  const uint32_t before = list != nullptr ? rl_hud::LoadU32(list + 8) : 0;
  __imp__sub_820F8720(ctx, base);
  if (list == nullptr || rl_hud::LoadU32(list + 8) != before + 1) return;   // the list is full: nothing was added
  const uint32_t quad = rl_hud::LoadU32(list + 12) + before * 80;
  if (rl_guest_mem::Resolve(base, quad, 80) != nullptr) rl_hud::Mark(base + quad);
}
