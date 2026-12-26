// SEGA Rally Online Arcade -- the picture's shape ([Graphics] aspect_ratio).
//
// This file is the game's side: the 3D scene is drawn at the wanted shape (more
// scenery at the sides at 21:9, less at 4:3, the same vertical view, nothing
// stretched). The renderer's side is in rl_plume.cpp: every picture made wider
// or narrower by (wanted / 16:9) and shown at the wanted shape (HostX and the
// present), and the HUD and menus kept in their 16:9 proportions in the centre
// of it (Hud2DOn and what follows it). What was found out about the game is
// summed up here.
//
// What decides the shape of the 3D picture. The game keeps a display block at
// 0x82D326A8: +12 is an index (0 = 4:3, 1 = 16:9) set at start-up from
// XGetVideoMode's widescreen flag (sub_825C3258), +16 the aspect in force, a
// float always taken from a three-entry table in the executable's read-only
// data at 0x820B2870 = {4/3, 16/9, 1.6}. Everything else stays 1280x720: the
// back buffer, every target, the HUD's coordinates. The game's own 4:3 mode
// only puts 4/3 into the aspect and leaves the console's scaler to stretch the
// 16:9 buffer to a 4:3 screen: an "anamorphic" picture. This port does the
// same with any shape: the game draws its 1280x720 frame with the wanted
// aspect in its camera, and the renderer makes every picture wider (or
// narrower) by wanted / (16/9) and shows the result at the wanted shape
// (rl_plume.cpp, HostX and the present).
//
// The one perspective builder, sub_825BF6D8(out, fov, aspect, near, far), is a
// vertical-field-of-view matrix (x scale = cot(fov/2) / aspect, fov 60
// degrees). Its four callers all hand it the float at +16 and the current
// camera record's fov and planes:
//
//   sub_8267FD48  the general "set the projection" of the current camera (nine
//                 callers); the frustum planes used for culling are then
//                 extracted from view x projection (sub_825C5438 ->
//                 sub_825C50B8), so culling widens with the picture;
//   sub_826848D0  the game's init;
//   sub_8266F188  a second frustum of the current camera, with its own near
//                 and far planes, that only feeds plane extraction
//                 (sub_825C50B8): a culling frustum for the main view, so it
//                 MUST be widened or objects would vanish early at the sides;
//   sub_826D2210  the current camera's projection times an object's matrix,
//                 tested against a constant (a visibility or facing test for
//                 that camera): widened with it.
//
// None of them is a shadow or reflection camera. The one square camera found
// is sub_826FAA50: it writes 1.0 into +16 for a pass of its own and puts the
// old value back afterwards; 1.0 is left alone here.
//
// Where the shape is put in. The builder is hooked: an aspect handed to it
// that is the game's 16:9 or a shape this run used before becomes the one in
// force; anything else (1.0, a split screen's sub-rectangle) is passed on
// unchanged. That alone covers every projection, and the culling with them,
// whatever copy of the value the caller read it from: the table fills +16
// again and again (sub_82722B78 at every camera set-up), the viewport objects
// of sub_82694DA8 / sub_82694E20 take it from the table when they are made and
// sub_82685B00 copies an object's back into +16, sub_82687E58 keeps one at
// +188.
//
// Besides the projections, +16 is read by sub_82758B28, which builds a
// full-screen quad in view space from -1.5 * aspect to +1.5 * aspect: with only
// the builder widened that quad would stay 16:9 wide and leave the sides of a
// wider picture uncovered, so +16 is given the shape in force on the way into
// it (and after start-up and every viewport change). Every other reader of +16
// (sub_826907D8, sub_826B5EA0, sub_826CBB58, sub_826CC810, sub_82743538,
// sub_82778908: 2D sizes) reads it only when the index at +12 is 0, the game's
// own 4:3 mode, which stays off: the HUD never sees the value.
//
// The menus are such a 3D scene behind the 2D (sub_8277EC58 sets its camera up,
// once a frame, on the title and every menu screen and never in a race).
// sub_82758B28 draws two quads in it, both a number times the aspect wide: the
// backdrop (1.5 high and 1.5 * aspect wide each way, 2.75 away: 94.5 % of the
// view, so the black border around it is the game's own), which has to widen
// with the picture, and the SEGA RALLY logo (0.9 and 0.9 * aspect, 2.65 away), a
// picture that has to keep its shape: it gets the game's 16:9 back. When the
// picture is narrower than 16:9 the 2D is as wide as the picture and so smaller
// than its height allows (rl_plume.cpp, GetCentreBlock); cards and logo drawn
// with the full height would then run into the text. So there the menus' camera,
// and only that one, keeps the game's width of view and shows more above and
// below, and the backdrop quad grows by the same amount. A race keeps its
// vertical view at every shape.
//
// The table itself (0x820B2870, the obvious single place) cannot be written:
// it is in the executable's read-only section and a write there stops the
// game with an access violation (tried 2026-12-22).
//
// Not changed: the index at +12 stays 1. The game's 4:3 branches multiply a
// few HUD widths by +16; that is right only because (16/9) / (4/3) happens to
// be 4/3, and no other shape could reuse them.
//
// Under the emulated renderer (--gpu_plugin=xenos) nothing is changed: it
// would show the wider camera squeezed into 16:9.

#include "rl_aspect.h"

#include "rally_init.h"
#include "rl_guest_mem.h"
#include "rl_plume.h"

#include <rex/hook.h>
#include <rex/kernel/xboxkrnl/video.h>
#include <rex/logging.h>
#include <rex/system/xvideo.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace rl_aspect {
namespace {

constexpr float kSixteenNine = 16.0f / 9.0f;
// 4:3 to 32:9. Narrower than 16:9 shows less at the sides (the vertical view
// is the game's); wider than 32:9 is no screen anybody has.
constexpr float kNarrowest = 4.0f / 3.0f;
constexpr float kWidest = 32.0f / 9.0f;

std::mutex g_text_mutex;
std::string g_in_force = "16:9";            // what Setting() answers (RL_ASPECT included)
std::string g_env_note;                     // RL_ASPECT not understood: logged later, the log is not open yet

// What the game is told when it asks for the console's video mode (it does so at
// its start). 1280x720 whatever the window is (rl_settings.cpp,
// SetNewFileDefaults): logged at every new window size that differs from it, and
// always with RL_VIDEO_MODE_LOG=1.
void LogVideoMode(uint32_t window_w, uint32_t window_h) {
  static const bool always = std::getenv("RL_VIDEO_MODE_LOG") != nullptr;
  rex::system::X_VIDEO_MODE mode;
  rex::kernel::xboxkrnl::VdQueryVideoMode(&mode);
  const uint32_t w = mode.display_width, h = mode.display_height, wide = mode.is_widescreen, hd = mode.is_hi_def;
  if (!always && w == 1280 && h == 720) return;
  REXLOG_WARN("video mode: window {}x{}; the game is told {}x{}, widescreen {}, high definition {}", window_w, window_h, w,
              h, wide, hd);
}

// RL_VIDEO_MODE_LOG=1: every change of what the game would be told, with either
// renderer (the emulated one shows its picture in that mode's shape). From the
// game's own frame.
void LogVideoModeChange() {
  static const bool on = std::getenv("RL_VIDEO_MODE_LOG") != nullptr;
  if (!on) return;
  static uint32_t last_w = 0, last_h = 0;   // g_game_mutex held
  rex::system::X_VIDEO_MODE mode;
  rex::kernel::xboxkrnl::VdQueryVideoMode(&mode);
  const uint32_t w = mode.display_width, h = mode.display_height, wide = mode.is_widescreen;
  if (w == last_w && h == last_h) return;
  last_w = w;
  last_h = h;
  REXLOG_WARN("video mode: from now on the game would be told {}x{}, widescreen {}", w, h, wide);
}

std::atomic<float> g_wanted{kSixteenNine};
std::atomic<bool> g_follows_window{false};  // the setting in force is `auto`

std::string Normalised(std::string_view text) {
  std::string t(text);
  while (!t.empty() && std::isspace(static_cast<unsigned char>(t.back()))) t.pop_back();
  size_t lead = 0;
  while (lead < t.size() && std::isspace(static_cast<unsigned char>(t[lead]))) ++lead;
  t.erase(0, lead);
  for (char& c : t) c = char(std::tolower(static_cast<unsigned char>(c)));
  if (t == "window") t = "auto";
  return t;
}

// "21:9", "2.37" -> width / height; 0 for "auto"; -1 when not understood or out of range.
float Parse(const std::string& t) {
  if (t == "auto") return 0.0f;
  float w = 0.0f, h = 0.0f, aspect = -1.0f;
  char tail = 0;
  if (std::sscanf(t.c_str(), "%f:%f%c", &w, &h, &tail) == 2 && w > 0.0f && h > 0.0f) {
    aspect = w / h;
  } else {
    char* end = nullptr;
    const float n = std::strtof(t.c_str(), &end);
    if (!t.empty() && end != nullptr && *end == '\0') aspect = n;
  }
  if (!(aspect > kNarrowest - 0.005f) || aspect > kWidest + 0.005f) return -1.0f;
  if (std::fabs(aspect - kSixteenNine) < 0.005f) return kSixteenNine;   // the game's own, exactly
  return std::clamp(aspect, kNarrowest, kWidest);
}

// The window's shape for `auto`, held between 4:3 and 32:9.
float ShapeOfWindow(uint32_t w, uint32_t h) {
  if (w == 0 || h == 0) return kSixteenNine;
  const float aspect = std::clamp(float(w) / float(h), kNarrowest, kWidest);
  return std::fabs(aspect - kSixteenNine) < 0.005f ? kSixteenNine : aspect;
}

std::atomic<uint32_t> g_window_w{0}, g_window_h{0};   // the last size that stood still

void TakeUp(const std::string& text, float aspect, const char* where) {
  {
    std::lock_guard<std::mutex> lock(g_text_mutex);
    g_in_force = text;
  }
  g_follows_window.store(aspect == 0.0f);
  const float now = aspect == 0.0f ? ShapeOfWindow(g_window_w.load(), g_window_h.load()) : aspect;
  if (g_wanted.exchange(now) != now) {
    REXLOG_WARN("aspect: {} = {}: the picture is {:.4f}:1 (16:9 = 1.7778)", where, text, now);
  }
}

}  // namespace

bool SetFromIni(const std::string* text) {
  bool ok = true;
  if (text != nullptr) {
    const std::string t = Normalised(*text);
    const float aspect = Parse(t);
    if (aspect < 0.0f) {
      ok = false;
    } else {
      g_in_force = t;
      g_follows_window.store(aspect == 0.0f);
      g_wanted.store(aspect == 0.0f ? kSixteenNine : aspect);   // `auto` takes the window's shape once there is one
    }
  }
  // RL_ASPECT=21:9: this run only; the file is left as it is.
  if (const char* v = std::getenv("RL_ASPECT"); v != nullptr && *v != '\0') {
    const std::string t = Normalised(v);
    const float aspect = Parse(t);
    if (aspect < 0.0f) {
      g_env_note = std::string("RL_ASPECT=") + v + " ignored (want W:H, a number or auto, from 4:3 to 32:9)";
    } else {
      g_in_force = t;
      g_follows_window.store(aspect == 0.0f);
      g_wanted.store(aspect == 0.0f ? kSixteenNine : aspect);
      g_env_note = "RL_ASPECT=" + t + " (a test switch) for this run";
    }
  }
  return ok;
}

bool Pick(std::string_view text) {
  const std::string t = Normalised(text);
  const float aspect = Parse(t);
  if (aspect < 0.0f) return false;
  TakeUp(t, aspect, "the settings");
  return true;
}

std::string Setting() {
  std::lock_guard<std::mutex> lock(g_text_mutex);
  return g_in_force;
}

float Wanted() { return g_wanted.load(); }

void SetWindowSize(uint32_t width, uint32_t height) {
  if (width == 0 || height == 0) return;   // minimised: keep the last real size
  // The renderer's thread only.
  static uint32_t seen_w = 0, seen_h = 0, still = 0;
  if (width != seen_w || height != seen_h) {
    seen_w = width;
    seen_h = height;
    still = 0;
    return;
  }
  if (still < 4 && ++still == 4) {
    g_window_w.store(width);
    g_window_h.store(height);
    LogVideoMode(width, height);
  }
  if (still < 4 || !g_follows_window.load()) return;
  const float shape = ShapeOfWindow(width, height);
  if (g_wanted.exchange(shape) != shape) {
    REXLOG_WARN("aspect: auto: the window is {}x{}, so the picture is {:.4f}:1", width, height, shape);
  }
}

// Not in the header: the game's side below, once, when the log is open.
void LogStartupNote() {
  if (!g_env_note.empty()) REXLOG_WARN("aspect: {}", g_env_note);
  if (!rl_plume::Enabled() && g_wanted.load() != kSixteenNine) {
    REXLOG_WARN("aspect: aspect_ratio = {} is not used with the emulated renderer; the picture stays 16:9",
                Setting());
  }
}

}  // namespace rl_aspect

// ---------------------------------------------------------------------------- the game's side

namespace {

constexpr uint32_t kDisplay = 0x82D326A8;        // the display block
constexpr uint32_t kAspectIndex = kDisplay + 12; // 0 = 4:3, 1 = 16:9
constexpr uint32_t kAspectNow = kDisplay + 16;   // the aspect in force (float)
constexpr float kGameWide = 16.0f / 9.0f;
constexpr uint32_t kCameras = 0x82D32720;               // the camera records, 1232 bytes each
constexpr uint32_t kCameraNow = kCameras + 19712;       // the current one's index
constexpr uint32_t kCameraSize = 1232, kCameraFov = 1208;   // radians, vertical

thread_local int t_menu_quad = -1;         // inside sub_82758B28: 0 the backdrop comes next, 1 the logo
thread_local bool t_menu_camera = false;   // inside sub_8277EC58, before its projection

uint32_t LoadU32(const uint8_t* base, uint32_t ea) {
  uint32_t v;
  std::memcpy(&v, base + ea, 4);
  return std::byteswap(v);
}
float LoadF32(const uint8_t* base, uint32_t ea) { return std::bit_cast<float>(LoadU32(base, ea)); }
void StoreF32(uint8_t* base, uint32_t ea, float value) {
  const uint32_t v = std::byteswap(std::bit_cast<uint32_t>(value));
  std::memcpy(base + ea, &v, 4);
}

// The game's threads: the shape last written into the game, and every shape
// written before it this run (the game may still hold copies of those).
std::mutex g_game_mutex;
float g_applied = kGameWide;
std::vector<float> g_old_shapes{kGameWide};

bool IsOldShape(float value) {
  return value != g_applied && std::find(g_old_shapes.begin(), g_old_shapes.end(), value) != g_old_shapes.end();
}

// The shape the game's camera should have now.
float GameShape() {
  if (!rl_plume::Enabled()) return kGameWide;
  return rl_aspect::Wanted();
}

// Writes a new shape into the game when the wanted one changed. g_game_mutex held.
void ApplyLocked(uint8_t* base) {
  static bool said_env = false;
  if (!said_env) {
    said_env = true;
    rl_aspect::LogStartupNote();   // here: when the setting was read the log was not open
  }
  rl_aspect::LogVideoModeChange();
  const float want = GameShape();
  if (want == g_applied) return;
  if (!rl_guest_mem::Readable(kDisplay, 32)) return;
  const float was = g_applied;
  if (std::find(g_old_shapes.begin(), g_old_shapes.end(), was) == g_old_shapes.end()) g_old_shapes.push_back(was);
  g_applied = want;
  const uint32_t index = LoadU32(base, kAspectIndex);
  const float now = LoadF32(base, kAspectNow);
  if (index == 1 && (now == was || IsOldShape(now))) StoreF32(base, kAspectNow, want);
  REXLOG_WARN("aspect: the game's camera is {:.4f}:1 from now on (was {:.4f}; display index {}, the aspect in "
              "force {:.4f})", want, was, index, LoadF32(base, kAspectNow));
  if (index != 1) {
    REXLOG_WARN("aspect: the game is in its own 4:3 mode (index {}); its aspect in force is left alone", index);
  }
}

}  // namespace

// sub_825C3258: start-up. Reads the video mode and fills the display block,
// the aspect from the table (16:9): the wanted shape goes in after it.
REX_HOOK_RAW(sub_825C3258) {
  __imp__sub_825C3258(ctx, base);
  if (std::getenv("RL_VIDEO_MODE_LOG") != nullptr) {
    REXLOG_WARN("video mode: what the game made of it: display index {} (1 = wide, 0 = its 4:3 mode)",
                LoadU32(base, kAspectIndex));
  }
  std::lock_guard<std::mutex> lock(g_game_mutex);
  ApplyLocked(base);
  if (LoadU32(base, kAspectIndex) == 1 && IsOldShape(LoadF32(base, kAspectNow))) {
    StoreF32(base, kAspectNow, g_applied);
  }
}

// sub_82758B28: the one reader of the aspect in force besides the
// projections (a quad in view space, 1.5 * aspect each side of the middle).
// Since the table cannot be changed, sub_82722B78 puts the game's 16:9 back
// into the display block every time it sets a camera up; given the shape in
// force here.
REX_HOOK_RAW(sub_82758B28) {
  {
    std::lock_guard<std::mutex> lock(g_game_mutex);
    ApplyLocked(base);
    if (LoadU32(base, kAspectIndex) == 1 && IsOldShape(LoadF32(base, kAspectNow))) {
      StoreF32(base, kAspectNow, g_applied);
    }
  }
  t_menu_quad = 0;
  __imp__sub_82758B28(ctx, base);
  t_menu_quad = -1;
}

// sub_82773E38(scene, r4 primitive, r5 vertices, ...): draws such a quad; four
// corners of x, y, z on the caller's stack. Only the two of sub_82758B28 are fitted.
REX_HOOK_RAW(sub_82773E38) {
  if (t_menu_quad >= 0 && LoadU32(base, kAspectIndex) == 1 && rl_guest_mem::Readable(ctx.r5.u32, 48)) {
    const bool logo = t_menu_quad++ == 1;
    const float fit = kGameWide / LoadF32(base, kAspectNow);
    const float x = logo ? fit : std::max(fit, 1.0f), y = logo ? 1.0f : std::max(fit, 1.0f);
    for (uint32_t v = ctx.r5.u32; v < ctx.r5.u32 + 48; v += 12) {
      StoreF32(base, v, LoadF32(base, v) * x);
      StoreF32(base, v + 4, LoadF32(base, v + 4) * y);
    }
  }
  __imp__sub_82773E38(ctx, base);
}

// sub_8277EC58: the menus' 3D scene. It gives the current camera a view of 60
// degrees and has sub_8267FD48(f1 aspect) make the projection of it.
REX_HOOK_RAW(sub_8277EC58) {
  t_menu_camera = true;
  __imp__sub_8277EC58(ctx, base);
  t_menu_camera = false;
}
REX_HOOK_RAW(sub_8267FD48) {
  if (!std::exchange(t_menu_camera, false)) {   // the scene's first projection is its own
    __imp__sub_8267FD48(ctx, base);
    return;
  }
  float aspect = float(ctx.f1.f64);
  {
    std::lock_guard<std::mutex> lock(g_game_mutex);
    ApplyLocked(base);
    if (IsOldShape(aspect)) aspect = g_applied;   // as the builder below will take it
  }
  const uint32_t fov = kCameras + LoadU32(base, kCameraNow) * kCameraSize + kCameraFov;
  if (!(aspect < kGameWide - 0.001f) || !(aspect > 0.0f) || !rl_guest_mem::Readable(fov, 4)) {
    __imp__sub_8267FD48(ctx, base);
    return;
  }
  const float was = LoadF32(base, fov);
  StoreF32(base, fov, 2.0f * std::atan(std::tan(was * 0.5f) * kGameWide / aspect));
  __imp__sub_8267FD48(ctx, base);
  StoreF32(base, fov, was);   // the game's own again; what draws reads the matrix
}

// sub_82685B00(viewport object): makes a viewport current and copies the
// object's aspect into the display block. An object made before a change of
// shape still has the old one.
REX_HOOK_RAW(sub_82685B00) {
  __imp__sub_82685B00(ctx, base);
  std::lock_guard<std::mutex> lock(g_game_mutex);
  ApplyLocked(base);
  if (LoadU32(base, kAspectIndex) == 1 && IsOldShape(LoadF32(base, kAspectNow))) {
    StoreF32(base, kAspectNow, g_applied);
  }
}

// sub_825BF6D8(out, f1 fov, f2 aspect, f3 near, f4 far): the perspective
// builder. A change of the setting is written into the game here (the first
// projection after it), and an old shape handed in becomes the one in force.
REX_HOOK_RAW(sub_825BF6D8) {
  {
    std::lock_guard<std::mutex> lock(g_game_mutex);
    ApplyLocked(base);
    const float given = float(ctx.f2.f64);
    if (IsOldShape(given)) {
      static std::atomic<int> said{0};
      if (said.fetch_add(1) < 3) {
        REXLOG_WARN("aspect: a projection asked for {:.4f}:1 (an old shape; from {:08X}) is made at {:.4f}:1", given,
                    uint32_t(ctx.lr), g_applied);
      }
      ctx.f2.f64 = double(g_applied);
    }
  }
  __imp__sub_825BF6D8(ctx, base);
}
