// rally.ini: the player's settings file, with the same sections, key names and
// meanings as daytona_recomp's daytona.ini for the settings this port has
// today, so that the two ports share them and later features land on the same
// keys:
//   [Display]     resolution, fullscreen, monitor, vsync, startup_hint
//   [Graphics]    internal_resolution_scale, antialiasing, aspect_ratio, hud_position,
//                 anisotropic_filtering, gamma_ramp
//   [Wheel]       enabled, rotation, force_feedback, force_feedback_*, steering_axis,
//                 accelerator_axis, brake_axis, buttons, device, log
//   [Storage]     cache_path, user_data_path, game_path
//   [Controller]  stick_dead_zone (another number is this game's own), stick_speed
//   [Updates]     check_at_start, skip_version
//   [Diagnostics] log_level, log_max_files, log_max_file_size_mb, stick_log
// A key the port does not act on is not in the template.
//
// A key becomes an SDK setting (rex/cvar.h) or one of this port's own (InForce,
// rl_aspect, rl_hud, rl_frame_rate). The settings menu (rl_menu_settings.cpp)
// shows what is in force and writes the keys the player changed there, each in
// its place, every other line as it was. The SDK's own reader takes only the
// lines above the first section, so the two never apply the same line.
//
// Ported from daytona_recomp's src/main.cpp.

#include "rl_settings.h"
#include "rl_aspect.h"
#include "rl_hud.h"
#include "rl_plume.h"
#include "rl_frame_rate.h"
#include "rl_wheel.h"

#include <ports_menu/ports_menu.h>   // text_size_of, text_size_word
#include <ports_menu_rexglue/ini_edit.h>

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/logging/api.h>
#include <rex/rex_app.h>   // rex::PathConfig

#include <algorithm>
#include <bit>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace rl_settings {
namespace {

// ------------------------------------------------------------------ text helpers

std::string Trim(std::string_view value) {
  const auto is_space = [](unsigned char c) { return std::isspace(c) != 0; };
  while (!value.empty() && is_space(static_cast<unsigned char>(value.front()))) value.remove_prefix(1);
  while (!value.empty() && is_space(static_cast<unsigned char>(value.back()))) value.remove_suffix(1);
  return std::string(value);
}

std::string Lower(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return value;
}

std::string StripInlineComment(std::string_view value) {
  const size_t comment = value.find_first_of("#;");
  if (comment != std::string_view::npos) value = value.substr(0, comment);
  return Trim(value);
}

std::optional<int32_t> ParseInt(std::string_view value) {
  const std::string text = Trim(value);
  int32_t out = 0;
  auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), out);
  if (ec != std::errc() || ptr != text.data() + text.size()) return std::nullopt;
  return out;
}

std::optional<bool> ParseBool(std::string_view value) {
  const std::string lowered = Lower(Trim(value));
  if (lowered == "true" || lowered == "yes" || lowered == "on" || lowered == "1") return true;
  if (lowered == "false" || lowered == "no" || lowered == "off" || lowered == "0") return false;
  return std::nullopt;
}

std::optional<std::pair<int32_t, int32_t>> ParseResolution(std::string_view value) {
  std::string text = Lower(Trim(value));
  const size_t sep = text.find('x');
  if (sep == std::string::npos) return std::nullopt;
  auto width = ParseInt(text.substr(0, sep));
  auto height = ParseInt(text.substr(sep + 1));
  if (!width || !height || *width <= 0 || *height <= 0) return std::nullopt;
  return std::pair<int32_t, int32_t>(*width, *height);
}

int32_t ClampInt(int32_t value, int32_t lo, int32_t hi) { return std::clamp(value, lo, hi); }

void SetCvar(std::string_view name, std::string_view value) { rex::cvar::SetFlagByName(name, value); }
void SetCvarInt(std::string_view name, int32_t value) { SetCvar(name, std::to_string(value)); }
void SetCvarBool(std::string_view name, bool value) { SetCvar(name, value ? "true" : "false"); }

// What the file said that was not understood: the log is not open when the file is
// read, so the lines wait here.
std::vector<std::string> g_ini_warnings;
std::string g_ini_note;   // and what this start changed in it (SwitchWheelOn)
std::filesystem::path g_saved_beside;   // the newest rally.ini.saved*, if any

void NoteBadIniValue(std::string_view key, std::string_view value, std::string_view wanted) {
  const size_t dot = key.find('.');
  const std::string section = dot == std::string_view::npos ? std::string() : std::string(key.substr(0, dot));
  const std::string name(dot == std::string_view::npos ? key : key.substr(dot + 1));
  g_ini_warnings.push_back((section.empty() ? std::string() : "[" + section + "] ") + name + " = " +
                           Trim(value) + " is not understood (" + std::string(wanted) +
                           "); the line is ignored");
}

// ------------------------------------------------------------------ the file's folder paths
// A folder typed in the ini, in UTF-8. (daytona_recomp also accepts the Windows code page for
// files written before it settled on UTF-8; this file is new.)
std::filesystem::path ResolveIniPath(const std::filesystem::path& base_dir, std::string_view key,
                                     std::string_view value) {
  const std::string text = Trim(value);
  if (text.empty()) return {};
  std::filesystem::path path;
  try {
    path = rex::to_path(text);   // from UTF-8
  } catch (...) {
    path.clear();
  }
  if (path.empty()) {
    NoteBadIniValue("storage." + std::string(key), text, "a folder, in UTF-8");
    return {};
  }
  return path.is_absolute() ? path : base_dir / path;
}

std::filesystem::path g_ini_game_path;

}  // namespace

Picked& InForce() {
  static Picked picked;
  return picked;
}

void PickInternalResolution(int scale) {
  InForce().scale = std::clamp(scale, 0, 6);
  rl_plume::SetInternalResolutionScale(InForce().scale);
}

#ifdef RALLY_EMULATED_GPU
void TellEmulatedRenderer() {
  // It has no "window's size"; that stays at 1. Its filtering counts 1 = 1:1 to
  // 5 = 16:1, 0 = none, -1 = what the game asks for (its own default is 4:1).
  const auto level = ParseInt(InForce().anisotropic);
  const int filtering = InForce().anisotropic == "app" ? -1 : level ? std::bit_width(unsigned(*level)) : 0;
  for (const auto& [name, value] : {std::pair{"resolution_scale", std::max(InForce().scale, 1)},
                                    std::pair{"anisotropic_override", filtering}}) {
    if (rex::cvar::HasNonDefaultValue(name)) continue;
    rex::cvar::SetFlagByNameOrDefer(name, std::to_string(value));
    REXLOG_WARN("the emulated renderer: {} = {}, from rally.ini", name, value);
  }
}
#endif

namespace {

// ------------------------------------------------------------------ the template
// What a new file holds. The comments are daytona.ini's words where the meaning is the same.

bool OnSteamDeck() {
  const char* deck = std::getenv("SteamDeck");
  return deck != nullptr && deck[0] == '1';
}

}  // namespace

const char* NewFileAspect() { return OnSteamDeck() ? "auto" : "16:9"; }

namespace {

// Above [Wheel] enabled.
constexpr const char* kWheelNote =
    "# A steering wheel is found by itself and becomes player 1's; the keyboard\n"
    "# and a gamepad keep their buttons and the menus beside it, but in a race,\n"
    "# from the wheel's first movement in it, the game steers and reads the\n"
    "# pedals from the wheel alone. A wheel nobody touches changes nothing.\n"
    "# false = leave a wheel alone.\n"
    "# (Tried with one real wheel so far: reports are welcome.)\n";

// Files from before the port could use a wheel say `enabled = false` under this
// comment, which the player never chose. It is switched on once, where both still
// stand as the template wrote them; the new comment takes the old one's place, so
// that a `false` set later stays. (A player who wanted the `false` of the template
// cannot be told from one who never looked: RUN.release.txt says so.)
void SwitchWheelOn(const std::filesystem::path& path) {
  std::string old = "# true gives a steering wheel the game finds to player 1. Off for now: this\n"
                    "# port has not been tried with a wheel yet. (Have the wheel plugged in\n"
                    "# before the game starts.)\n"
                    "enabled = false\n";
  std::string now = std::string(kWheelNote) + "enabled = true\n";
  std::string text;
  bool exists = false;
  if (!pmenu::rexglue::ReadWholeFile(path, text, exists) || !exists) return;
  size_t at = text.find(old);
  if (at == std::string::npos) {   // the file as Windows writes it
    for (std::string* s : {&old, &now}) {
      std::string lines;
      for (const char c : *s) lines += c == '\n' ? std::string("\r\n") : std::string(1, c);
      *s = std::move(lines);
    }
    at = text.find(old);
  }
  if (at == std::string::npos) return;
  text.replace(at, old.size(), now);
  std::string why;
  const bool saved = ReplaceTextFile(path, text, &why);
  g_ini_note = saved ? "[Wheel] enabled is true now: this version can use a steering wheel. Set it to false to leave a "
                       "wheel alone"
                     : "[Wheel] enabled could not be set to true (" + why + ")";
}

void WriteDefaultIni(const std::filesystem::path& path) {
  if (std::filesystem::exists(path)) return;
  std::ofstream file(path);
  if (!file) return;
  const bool deck = OnSteamDeck();
  file << "# SEGA Rally Online Arcade Recompiled PC settings\n"
       << "# Edit this file, then restart the game.\n"
       << "\n"
       << "[Display]\n"
       << "# Window size as WxH (host window).\n"
       << (deck ? "resolution = 1280x800\n" : "resolution = 1920x1080\n")
       << "fullscreen = false\n"
       << "monitor = 0\n"
       << "# true shows the picture without tearing, where the screen can do that\n"
       << "# without waiting.\n"
       << "vsync = true\n"
       << "# Pictures per second. game = what the game itself does (60 in the menus,\n"
       << "# 30 in a race), 60 = 60 in a race too, display = as many as the display\n"
       << "# shows, or a number from 61 to 480. The race keeps its speed.\n"
       << "refresh_rate = game\n"
       << "# The size of the text in the F4 settings, the notices and the set-up window:\n"
       << "# tiny, small, normal or large. Can also be changed in the F4 settings, at once.\n"
       << "settings_text_size = normal\n"
       << "# true shows the keys worth knowing (settings, fullscreen) for ten seconds\n"
       << "# when the game starts.\n"
       << "startup_hint = true\n"
       << "\n"
       << "[Graphics]\n"
       << "# The game is drawn at 1280x720 times this, then scaled to the window:\n"
       << "# 1 = 1280x720 (as on the console), 2 = 2560x1440, 3 = 3840x2160 (4K),\n"
       << "# up to 6. Or `window`: drawn at the window's own size, pixel for pixel,\n"
       << "# following the window when it is resized or goes fullscreen. The F4\n"
       << "# settings change it at once. The picture's shape is aspect_ratio below at\n"
       << "# every setting.\n"
       << "internal_resolution_scale = 1\n"
       << "# Smooths the edges of the 3D picture: off, or 2, 4, 8 samples a pixel (MSAA; the\n"
       << "# console uses 4). Leaves and fences too; not the HUD, and not the picture on a\n"
       << "# surface: that is the setting above. 8 at a high internal resolution needs a lot\n"
       << "# of graphics memory. More than the graphics card can do becomes the next lower one.\n"
       << "antialiasing = off\n"
       << "# The shape of the picture: 16:9 (as on the console), auto (the shape of the\n"
       << "# window: your monitor's when fullscreen), 16:10, 21:9, 32:9, 4:3, or any\n"
       << "# width:height from 4:3 to 32:9. A wider setting shows MORE of the track to\n"
       << "# the sides, not a stretched picture; the HUD and the menus keep their\n"
       << "# proportions and stay in a 16:9 block in the middle. The F4 settings change\n"
       << "# it at once.\n"
       << "aspect_ratio = " << NewFileAspect() << "\n"
       << "# Where the race HUD sits when aspect_ratio is wider than 16:9. centre = all\n"
       << "# of it in the 16:9 block in the middle. edges = the race times at the left\n"
       << "# edge of the screen; position, lap, ghost and record times and the rev\n"
       << "# counter at the right edge; the course bar and the countdown stay in the\n"
       << "# middle, and so do the menus. Can also be changed in the F4 settings, at once.\n"
       << "hud_position = centre\n"
       << "# How textures seen at a slant are filtered: app (what the game asks for), off,\n"
       << "# or 2, 4, 8, 16 for every texture. Higher keeps the road and distant ground\n"
       << "# sharper. Read when the game starts.\n"
       << "anisotropic_filtering = app\n"
       << "# on = the picture as the console sends it to a TV (its display gamma ramp:\n"
       << "# lighter middle tones, as the emulated renderer shows it); off = as the game\n"
       << "# draws it.\n"
       << "gamma_ramp = on\n"
       << "\n"
       << "[Wheel]\n"
       << kWheelNote << "enabled = true\n"
       << "# Degrees the wheel turns, lock to lock, as set in its own software\n"
       << "# (900 on most). The game was made for the console's wheel, which we take to\n"
       << "# turn 270 degrees, and has the car's full steering at a little under two\n"
       << "# thirds of that: about 85 degrees to each side, on any wheel, once this\n"
       << "# number is right. A lower number makes the steering calmer: 170 with a wheel\n"
       << "# set to 270 spreads it over the whole turn.\n"
       << "rotation = 270\n"
       << "# Force feedback: the game's own wheel force, one that holds the pull to the\n"
       << "# middle, the tyres and the knock of a collision. false = none.\n"
       << "force_feedback = true\n"
       << "# How strong, in percent of what the game asks for. It asks for nearly all a\n"
       << "# wheel has, so this starts low: go up in small steps. Above 100 nothing is\n"
       << "# added.\n"
       << "force_feedback_strength = 35\n"
       << "# Whatever the strength, a race uses no more than a quarter of the wheel's\n"
       << "# force until its direction was tried. Nobody has felt this game's force on a\n"
       << "# PC wheel yet: F4 > Controls > Steering wheel > Test the forces asks about it\n"
       << "# after both pushes, and a yes writes the wheel's name here. It counts for that\n"
       << "# wheel and that direction only.\n"
       << "force_feedback_checked = false\n"
       << "# true turns every force around, the pull to the middle too. If the rim pulls\n"
       << "# away from the middle, stop and please report it; then try this, at a\n"
       << "# strength of 10. F4 > Controls > Steering wheel > Test the forces plays one\n"
       << "# force at a time, to see what the wheel does.\n"
       << "force_feedback_flip_push = false\n"
       << "# These three change forces this game never sends. daytona_recomp has them;\n"
       << "# here they do nothing in a race.\n"
       << "force_feedback_centring = 100\n"
       << "force_feedback_dead_zone = 0\n"
       << "force_feedback_light_steering = true\n"
       << "# Which joystick axis is which. Easiest set in the game: F4 > Controls >\n"
       << "# Steering wheel > Pedals and buttons, choose a row, then press the pedal (or\n"
       << "# turn the wheel). By hand: auto, or a number. A wheel is not a gamepad, so\n"
       << "# every make numbers its axes its own way; auto is steering 0, accelerator 1,\n"
       << "# brake 2 (on a Thrustmaster accelerator 2, brake 1). Add - to an axis whose\n"
       << "# value falls as the pedal goes down (accelerator_axis = 2-), + to one whose\n"
       << "# value rises, and half to a pedal that rests at the centre of its range\n"
       << "# (1+half). Pedals on a USB cable of their own: their vendor:product id first\n"
       << "# (1DD2:100C/1-).\n"
       << "steering_axis = auto\n"
       << "accelerator_axis = auto\n"
       << "brake_axis = auto\n"
       << "# Which button is which, as name:number pairs (also set by pressing them:\n"
       << "# \"Wheel buttons\" on that page). auto is a:0 b:1 x:2 y:3 shift_up:4\n"
       << "# shift_down:5 back:8 start:9 (Logitech's order; a Thrustmaster T300RS gets\n"
       << "# its own) with the d-pad from the hat. For an H-pattern shifter add its\n"
       << "# positions: gear1:12 gear2:13 gear3:14 gear4:15 (they count with the manual\n"
       << "# gearbox). A button on another device: name:vendor:product/number\n"
       << "# (shift_up:1DD2:100C/0). A name may be there up to four times, and any of\n"
       << "# its buttons does it (gear1:12 gear1:14).\n"
       << "buttons = auto\n"
       << "# Part of the device's name, for a wheel that is not recognised as one.\n"
       << "device =\n"
       << "# true writes the wheel's raw axes and buttons to the log as they change.\n"
       << "log = false\n"
       << "\n"
       << "[Storage]\n"
       << "# Where the game keeps what it makes for itself, such as its translated\n"
       << "# shaders (rally_shaders.bin).\n"
       << "cache_path = cache\n"
       << "# Leave empty to use the platform save folder.\n"
       << "user_data_path =\n"
       << "# Where the game is played from. Leave empty for the assets folder beside rally.exe.\n"
       << "# The set-up window fills this in when you choose \"Play from where it is\".\n"
       << "game_path =\n"
       << "\n"
       << "[Controller]\n"
       << "# The pad's left stick as steering.\n"
       << "# The part of the stick's travel around the centre that does nothing, in\n"
       << "# percent, 0 to 30. 20 is the game's own. Smaller for a precise stick, larger\n"
       << "# for one that drifts.\n"
       << "stick_dead_zone = 20\n"
       << "# How fast the steering follows the stick: slower, game, faster, fastest.\n"
       << "stick_speed = game\n"
       << "\n"
       << "[Updates]\n"
       << "# true: each start asks GitHub once whether a newer version is out, and gives up\n"
       << "# after 3 seconds. false: only when you ask for it. Also a switch on the F4\n"
       << "# Updates page.\n"
       << "check_at_start = true\n"
       << "# The version you chose \"Skip this version\" for: the start does not ask about it\n"
       << "# again. Leave empty to be asked about every newer one.\n"
       << "skip_version =\n"
       << "\n"
       << "[Diagnostics]\n"
       << "log_level = warn\n"
       << "log_max_files = 5\n"
       << "log_max_file_size_mb = 5\n"
       << "# true writes what the game makes of the stick, and what the stick\n"
       << "# settings did to it, into the log (also a switch on the F4 Debug page).\n"
       << "stick_log = false\n";
}

// ------------------------------------------------------------------ reading

std::unordered_map<std::string, std::string> ReadIni(const std::filesystem::path& path) {
  std::unordered_map<std::string, std::string> values;
  std::ifstream file(path);
  if (!file) return values;
  std::string section, line;
  while (std::getline(file, line)) {
    line = StripInlineComment(line);
    if (line.empty()) continue;
    if (line.front() == '[' && line.back() == ']') {
      section = Lower(Trim(std::string_view(line).substr(1, line.size() - 2)));
      continue;
    }
    const size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    std::string key = Lower(Trim(line.substr(0, eq)));
    std::string value = Trim(line.substr(eq + 1));
    if (!section.empty()) key = section + "." + key;
    values[std::move(key)] = std::move(value);
  }
  return values;
}

// Settings as a NEW file has them: a setting nobody changed is at its default, and
// for these the SDK's is not what a new file has.
void SetNewFileDefaults() {
  static constexpr std::pair<const char*, const char*> kDefaults[] = {
      {"fullscreen", "false"},      {"present_safe_area_x", "100"}, {"present_safe_area_y", "100"},
      {"log_level", "warn"},        {"log_max_files", "5"},
  };
  for (const auto& [name, value] : kDefaults) rex::cvar::SetDefault(name, value);
  const bool deck = OnSteamDeck();
  rex::cvar::SetDefault("window_width", deck ? "1280" : "1920");
  rex::cvar::SetDefault("window_height", deck ? "800" : "1080");
  // The console's video mode, which the game asks for at its start: 1280x720,
  // whatever the window is. Left at its own default the SDK takes the WINDOW's
  // size instead, each side by itself where it is not that side's default: a
  // 1920x1200 window gave 1280x1200, not wide, and the game went into its 4:3
  // mode. So 1280 and 720 must not be the defaults here. (A size on the command
  // line, or as a flat line of rally.ini, still wins.)
  for (const auto& [name, value] : {std::pair{"video_mode_width", "1280"}, std::pair{"video_mode_height", "720"}}) {
    rex::cvar::SetDefault(name, "0");
    if (rex::cvar::GetFlagByName(name) == "0") rex::cvar::SetFlagByName(name, value);
  }
  // This game asks for up to nine tenths of a wheel's force, all the time (100 in
  // daytona_recomp, whose game asks for a third).
  rex::cvar::SetDefault("wheel_force_feedback_strength", "35");
  // Which way its pushes go: the sign alone says it (rl_wheel.cpp).
  rex::cvar::SetDefault("wheel_force_feedback_ignore_direction_flag", "true");
}

// The port's own default keys, the same as daytona_recomp's (its
// SetKeyboardDefaults) so the two ports feel the same on a keyboard. The SDK's
// keyboard-as-a-controller layout is a generic one: its accelerator and brake
// are the mouse buttons, and nothing in it says "racing game". The settings menu
// (rl_menu_keys.cpp) rebinds them, "Default keys" there comes back to these, and
// a key saved in rally.ini keeps its saved value (these are set before the file
// is read).
//
// The pad (the game's own controls page, layout 1): the left stick or the D-pad
// steers, RT accelerates, LT brakes, A confirms and also accelerates, B goes back
// and is the handbrake, X brakes / reverses, Y looks back, the shoulders shift
// down and up, D-pad up toggles the driver names, Back changes the camera, Start
// starts and pauses. The keys on the buttons are Daytona's.
//
//   steer            Left / Right, or A / D
//   accelerate       Up, or W        (also "up" in the menus)
//   brake            Down, or S      (also "down" in the menus)
//   A / B            Space / Backspace (also 2 / 4); X and Y on 1 and 3
//   shoulders        Control / Shift, or Q / E
//   D-pad            5 6 7 8
//   Start            Return, or Escape
//   Back             Tab
//
// Up and Down are bound twice, to the trigger and to the stick's up and down:
// a race ignores the stick's up and down, and the menus are steered with them.
// The stick's keys ramp over 120 ms (mnk_stick_ramp_ms) so that a tap on a
// steering key is a small correction and not full lock. The right stick and the
// stick presses keep the SDK's keys: whether the game reads them is not known.
void SetKeyboardDefaults() {
  static constexpr std::pair<const char*, const char*> kDefaults[] = {
      {"keybind_lstick_left", "Left, A"},
      {"keybind_lstick_right", "Right, D"},
      {"keybind_lstick_up", "Up, W"},
      {"keybind_lstick_down", "Down, S"},
      {"keybind_right_trigger", "Up, W"},
      {"keybind_left_trigger", "Down, S"},
      {"keybind_x", "1"},
      {"keybind_a", "2, Space"},
      {"keybind_y", "3"},
      {"keybind_b", "4, Backspace"},
      {"keybind_left_shoulder", "Control, Q"},
      {"keybind_right_shoulder", "Shift, E"},
      {"keybind_dpad_up", "5"},
      {"keybind_dpad_down", "6"},
      {"keybind_dpad_left", "7"},
      {"keybind_dpad_right", "8"},
      {"keybind_start", "Return, Escape"},
      {"keybind_back", "Tab"},
      {"mnk_stick_ramp_ms", "120"},
  };
  for (const auto& [name, value] : kDefaults) {
    if (!rex::cvar::SetDefault(name, value)) {
      g_ini_warnings.push_back(std::string("keyboard: no setting named ") + name + " in this build");
    }
  }
}

// [Display] vsync: what the file had, and the value of the port's own "vsync" setting
// where the emulated renderer (which owns the SDK cvar of that name) is not linked in.
bool g_ini_vsync = true;
bool g_native_vsync = true;

void LoadIni(const std::filesystem::path& base_dir, rex::PathConfig& paths) {
  const std::filesystem::path ini_path = base_dir / "rally.ini";
  WriteDefaultIni(ini_path);
  const auto values = ReadIni(ini_path);

  const auto ini_value = [&values](const char* key) -> const std::string* {
    const auto it = values.find(key);
    return it == values.end() || Trim(it->second).empty() ? nullptr : &it->second;
  };
  const auto ini_bool = [&ini_value](const char* key) -> std::optional<bool> {
    const std::string* text = ini_value(key);
    if (text == nullptr) return std::nullopt;
    const auto value = ParseBool(*text);
    if (!value) NoteBadIniValue(key, *text, "true or false");
    return value;
  };
  const auto ini_int = [&ini_value](const char* key) -> std::optional<int32_t> {
    const std::string* text = ini_value(key);
    if (text == nullptr) return std::nullopt;
    const auto value = ParseInt(*text);
    if (!value) NoteBadIniValue(key, *text, "a whole number, nothing after it");
    return value;
  };
  const auto ini_word = [&ini_value](const char* key, const char* cvar) {
    const std::string* text = ini_value(key);
    if (text == nullptr) return;
    if (!rex::cvar::SetFlagByName(cvar, Lower(Trim(*text))) && rex::cvar::GetFlagInfo(cvar) != nullptr)
      NoteBadIniValue(key, *text, "not one of this setting's values");
  };

  // [Display]
  if (const std::string* text = ini_value("display.resolution")) {
    if (auto res = ParseResolution(*text)) {
      SetCvarInt("window_width", ClampInt(res->first, 640, 8192));
      SetCvarInt("window_height", ClampInt(res->second, 480, 8192));
    } else {
      NoteBadIniValue("display.resolution", *text, "a size as WIDTHxHEIGHT, 1280x720 for one");
    }
  }
  if (auto v = ini_bool("display.fullscreen")) SetCvarBool("fullscreen", *v);
  if (auto v = ini_bool("display.startup_hint")) SetCvarBool("show_startup_hints", *v);
  if (auto v = ini_int("display.monitor")) SetCvarInt("monitor", ClampInt(*v, 0, 16));
  if (auto v = ini_bool("display.vsync")) {
    // The "vsync" cvar belongs to the emulated renderer (SDK graphics/command_processor.cpp:38);
    // where it is not linked in, a deferred set keeps the value until something registers it
    //.
    rex::cvar::SetFlagByNameOrDefer("vsync", *v ? "true" : "false");
    rl_plume::SetVsync(*v);
    g_ini_vsync = *v;
  }
  if (const std::string* text = ini_value("display.settings_text_size")) {
    // An older file's "larger" is large, anything the menu does not know is normal. The line stays as typed.
    InForce().text_size = pmenu::text_size_word(pmenu::text_size_of(Lower(Trim(*text))));
  }
  if (const std::string* text = ini_value("display.refresh_rate")) {
    if (!rl_frame_rate::Set(*text))
      NoteBadIniValue("display.refresh_rate", *text, "game, 60, display or a number from 61 to 480");
  }

  // [Graphics]
  if (const std::string* text = ini_value("graphics.internal_resolution_scale")) {
    const auto number = ParseInt(*text);
    if (Lower(Trim(*text)) == "window") PickInternalResolution(0);
    else if (number && *number >= 1) PickInternalResolution(*number);
    else NoteBadIniValue("graphics.internal_resolution_scale", *text, "a whole number from 1 to 6, or window");
  }
  // (The native renderer's only: the emulated one always does what the game asks for.)
  if (const std::string* text = ini_value("graphics.antialiasing")) {
    std::string word = Lower(Trim(*text));
    if (word.size() == 2 && word[1] == 'x') word.pop_back();   // "4x"
    if (word == "none" || word == "0" || word == "1") word = "off";
    if (word == "off" || word == "2" || word == "4" || word == "8") {
      InForce().antialiasing = word;
      rl_plume::SetAntialiasing(word == "off" ? 1u : uint32_t(word[0] - '0'));
    } else if (!word.empty()) {
      NoteBadIniValue("graphics.antialiasing", *text, "off, 2, 4 or 8");
    }
  }
  // Also reads RL_ASPECT, the test switch, when the file has no key.
  if (const std::string* text = ini_value("graphics.aspect_ratio"); !rl_aspect::SetFromIni(text)) {
    NoteBadIniValue("graphics.aspect_ratio", *text, "W:H, a number or auto, from 4:3 to 32:9");
  }
  if (const std::string* text = ini_value("graphics.hud_position"); !rl_hud::SetFromIni(text)) {
    NoteBadIniValue("graphics.hud_position", *text, "centre or edges");
  }

  if (const std::string* text = ini_value("graphics.anisotropic_filtering")) {
    // Daytona's other spellings: auto and default, none, 8x.
    std::string word = Lower(Trim(*text));
    if (word == "auto" || word == "default") word = "app";
    if (word == "none") word = "off";
    if (word.size() > 1 && word.back() == 'x') word.pop_back();
    const auto number = ParseInt(word);
    bool known = true;
    if (word == "app") rl_plume::SetAnisotropicFiltering(-1);
    else if (word == "off" || (number && *number <= 1)) rl_plume::SetAnisotropicFiltering(0);
    else if (number && *number <= 16) rl_plume::SetAnisotropicFiltering(*number);
    else known = false;
    if (!known) NoteBadIniValue("graphics.anisotropic_filtering", *text, "app, off, 2, 4, 8 or 16");
    else InForce().anisotropic = !number ? word : *number <= 1 ? "off" : std::to_string(*number);
  }
  if (auto v = ini_bool("graphics.gamma_ramp")) {
    InForce().gamma_ramp = *v;
    rl_plume::SetGammaRamp(*v);
  }

  // [Wheel]
  for (const auto& [key, cvar] : {std::pair{"wheel.enabled", "wheel"},
                                  std::pair{"wheel.force_feedback", "wheel_force_feedback"},
                                  std::pair{"wheel.force_feedback_flip_push", "wheel_force_feedback_flip_push"},
                                  std::pair{"wheel.force_feedback_light_steering", "wheel_force_feedback_light_steering"},
                                  std::pair{"wheel.log", "wheel_log"}}) {
    if (auto v = ini_bool(key)) SetCvarBool(cvar, *v);
  }
  if (const std::string* text = ini_value("wheel.force_feedback_checked")) InForce().wheel_checked = Trim(*text);
  rl_wheel::SetChecked(InForce().wheel_checked);
  struct WheelNumber {
    const char* key;
    const char* cvar;
    int least, most;
  };
  for (const auto& [key, cvar, least, most] :
       {WheelNumber{"wheel.rotation", "wheel_rotation", 90, 1440},
        WheelNumber{"wheel.force_feedback_strength", "wheel_force_feedback_strength", 0, 400},
        WheelNumber{"wheel.force_feedback_centring", "wheel_force_feedback_centring", 0, 200},
        WheelNumber{"wheel.force_feedback_dead_zone", "wheel_force_feedback_dead_zone", 0, 25}}) {
    if (auto v = ini_int(key)) SetCvarInt(cvar, ClampInt(*v, least, most));
  }
  for (const auto& [key, cvar] : {std::pair{"wheel.steering_axis", "wheel_steering_axis"},
                                  std::pair{"wheel.accelerator_axis", "wheel_accelerator_axis"},
                                  std::pair{"wheel.brake_axis", "wheel_brake_axis"},
                                  std::pair{"wheel.buttons", "wheel_buttons"},
                                  std::pair{"wheel.device", "wheel_device"}}) {
    if (const std::string* text = ini_value(key)) rex::cvar::SetFlagByName(cvar, Trim(*text));   // (empty: auto)
  }

  // [Storage]
  if (const std::string* text = ini_value("storage.cache_path")) {
    if (auto p = ResolveIniPath(base_dir, "cache_path", *text); !p.empty()) paths.cache_root = p;
  }
  if (const std::string* text = ini_value("storage.user_data_path")) {
    if (auto p = ResolveIniPath(base_dir, "user_data_path", *text); !p.empty()) paths.user_data_root = p;
  }
  if (const std::string* text = ini_value("storage.game_path")) {
    const std::filesystem::path p = rex::to_path(Trim(*text));
    g_ini_game_path = p.is_absolute() ? p : base_dir / p;
  }

  // [Controller]: the pad's stick as steering (rl_stick.cpp).
  if (auto v = ini_int("controller.stick_dead_zone")) SetCvarInt("stick_dead_zone", ClampInt(*v, 0, 30));
  ini_word("controller.stick_speed", "stick_speed");

  // [Updates]: the check that a start makes by itself (rl_updates.cpp).
  if (auto v = ini_bool("updates.check_at_start")) InForce().check_at_start = *v;
  if (const std::string* text = ini_value("updates.skip_version")) InForce().skip_version = Trim(*text);

  // [Diagnostics]
  if (auto v = ini_bool("diagnostics.stick_log")) SetCvarBool("stick_log", *v);
  ini_word("diagnostics.log_level", "log_level");
  if (auto v = ini_int("diagnostics.log_max_files")) SetCvarInt("log_max_files", ClampInt(*v, 1, 50));
  if (auto v = ini_int("diagnostics.log_max_file_size_mb"))
    SetCvarInt("log_max_file_size_mb", ClampInt(*v, 1, 100));   // the SDK refuses more
}

// ------------------------------------------------------------------ writing

constexpr const char* kFlatMarker = "# Changed in the in-game settings overlay (read at startup)";

}  // namespace

const char* FlatMarker() { return kFlatMarker; }

namespace {

// The file itself where `path` is a link to it.
std::filesystem::path BehindLink(const std::filesystem::path& path) {
  std::error_code ec;
  if (std::filesystem::is_symlink(path, ec)) {
    if (auto real = std::filesystem::weakly_canonical(path, ec); !ec && !real.empty()) return real;
  }
  return path;
}

// The newest <name>.saved, .saved2, ... beside the file (ReplaceTextFile); empty: none.
std::filesystem::path NewestSaved(const std::filesystem::path& path) {
  const std::filesystem::path target = BehindLink(path);
  std::filesystem::path newest;
  std::filesystem::file_time_type when{};
  for (int n = 1; n < 100; ++n) {
    std::error_code ec;
    std::filesystem::path name = target;
    name += ".saved" + (n > 1 ? std::to_string(n) : std::string());
    const auto time = std::filesystem::last_write_time(name, ec);
    if (ec || (!newest.empty() && time < when)) continue;
    newest = std::move(name);
    when = time;
  }
  return newest;
}

}  // namespace

bool ReplaceTextFile(const std::filesystem::path& path, const std::string& text, std::string* why) {
  const auto fail = [why](std::string text) {
    if (why != nullptr) *why = std::move(text);
    return false;
  };
  std::error_code ec;
  const std::filesystem::path target = BehindLink(path);
  if (std::filesystem::exists(target, ec)) {
    std::ofstream probe(target, std::ios::binary | std::ios::app);
    if (!probe) return fail("the file cannot be written (is it read-only?)");
  }
  std::filesystem::path tmp = target;
  tmp += ".tmp";
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) return fail("its folder cannot be written");
    out << text;
    out.flush();
    if (!out) {
      out.close();
      std::filesystem::remove(tmp, ec);
      return fail("the write failed (is the disk full?)");
    }
  }
  if (const auto status = std::filesystem::status(target, ec); !ec && std::filesystem::exists(status))
    std::filesystem::permissions(tmp, status.permissions(), ec);
  // A scanner or OneDrive may hold the file for a moment: retry, then rewrite in place.
  // RL_TEST_INI_CUT=1, for a check: this program's first save cannot do that, and the
  // disk fills up half way through the file itself.
  static bool test_cut = std::getenv("RL_TEST_INI_CUT") != nullptr;
  const bool cut_short = std::exchange(test_cut, false);
  for (int attempt = 0;; ++attempt) {
    if (!cut_short) std::filesystem::rename(tmp, target, ec);
    else ec = std::make_error_code(std::errc::permission_denied);
    if (!ec) return true;
    if (attempt == 4) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  const std::string reason = ec.message();
  {
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    if (out) {
      out << (cut_short ? text.substr(0, text.size() / 2) : text);
      out.flush();
    }
    if (!out || cut_short) {
      // The file may be cut short now. The complete one stays beside it, under a
      // name of its own: the next save reads the short file, and writes over the
      // .tmp.
      out.close();
      std::filesystem::path kept = tmp;
      for (int n = 1; n < 100; ++n) {
        std::filesystem::path name = target;
        name += ".saved" + (n > 1 ? std::to_string(n) : std::string());
        if (std::filesystem::exists(name, ec)) continue;
        std::filesystem::rename(tmp, name, ec);
        if (!ec) kept = std::move(name);
        break;
      }
      const std::string text_why = "the new file could not take its place (" + reason +
                                   ") nor be written into it; all of it is in " + rex::path_to_utf8(kept.filename());
      REXLOG_ERROR("{}: {}. Rename that one to {} with the game closed", rex::path_to_utf8(target.filename()), text_why,
                   rex::path_to_utf8(target.filename()));
      return fail(text_why);
    }
  }
  std::filesystem::remove(tmp, ec);
  return true;
}

namespace {

// False when the file is there and could not be read to its end: what is missing
// must not be written away.
bool ReadLines(const std::filesystem::path& path, std::vector<std::string>& lines, bool& crlf) {
  std::string text;
  bool exists = false;
  if (!pmenu::rexglue::ReadWholeFile(path, text, exists) && exists) return false;
  std::istringstream in(text);
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') {
      crlf = true;
      line.pop_back();
    }
    lines.push_back(std::move(line));
  }
  return true;
}

// [section] key -> cvar: the same rows as daytona_recomp's table for the keys this port
// has. When a later feature lands on one of its keys, its row goes here.
struct IniBinding {
  const char* section;   // lower case
  const char* key;
  const char* cvar;
  const char* cvar2;     // the height of a WxH setting
};
constexpr IniBinding kIniBindings[] = {
    {"display", "resolution", "window_width", "window_height"},
    {"display", "fullscreen", "fullscreen", nullptr},
    {"display", "startup_hint", "show_startup_hints", nullptr},
    {"display", "monitor", "monitor", nullptr},
    {"display", "vsync", "vsync", nullptr},
    {"wheel", "enabled", "wheel", nullptr},
    {"wheel", "rotation", "wheel_rotation", nullptr},
    {"wheel", "force_feedback", "wheel_force_feedback", nullptr},
    {"wheel", "force_feedback_strength", "wheel_force_feedback_strength", nullptr},
    {"wheel", "force_feedback_flip_push", "wheel_force_feedback_flip_push", nullptr},
    {"wheel", "force_feedback_centring", "wheel_force_feedback_centring", nullptr},
    {"wheel", "force_feedback_dead_zone", "wheel_force_feedback_dead_zone", nullptr},
    {"wheel", "force_feedback_light_steering", "wheel_force_feedback_light_steering", nullptr},
    {"wheel", "steering_axis", "wheel_steering_axis", nullptr},
    {"wheel", "accelerator_axis", "wheel_accelerator_axis", nullptr},
    {"wheel", "brake_axis", "wheel_brake_axis", nullptr},
    {"wheel", "buttons", "wheel_buttons", nullptr},
    {"wheel", "device", "wheel_device", nullptr},
    {"wheel", "log", "wheel_log", nullptr},
    {"controller", "stick_dead_zone", "stick_dead_zone", nullptr},
    {"controller", "stick_speed", "stick_speed", nullptr},
    {"diagnostics", "stick_log", "stick_log", nullptr},
    {"diagnostics", "log_level", "log_level", nullptr},
    {"diagnostics", "log_max_files", "log_max_files", nullptr},
    {"diagnostics", "log_max_file_size_mb", "log_max_file_size_mb", nullptr},
};

std::optional<std::string> IniValueFromCvars(const IniBinding& b) {
  if (rex::cvar::GetFlagInfo(b.cvar) == nullptr) return std::nullopt;
  const std::string value = rex::cvar::GetFlagByName(b.cvar);
  if (b.cvar2 != nullptr) {
    if (rex::cvar::GetFlagInfo(b.cvar2) == nullptr) return std::nullopt;
    const std::string second = rex::cvar::GetFlagByName(b.cvar2);
    if (value.empty() || value == "0" || second.empty() || second == "0") return std::nullopt;
    return value + "x" + second;
  }
  if (value.empty()) return std::nullopt;
  return value;
}

// Every setting's value when the game started: a Save keeps a setting that has no
// [Section] key only when it changed since.
std::map<std::string, std::string> g_cvar_baseline;
bool g_cvar_baseline_taken = false;

}  // namespace

// ---------------------------------------------------------------------------- public

void ConfigurePaths(const std::filesystem::path& base_dir, rex::PathConfig& paths) {
  paths.cache_root = base_dir / "cache";   // before the ini: a key saved there wins
  paths.config_path = base_dir / "rally.ini";   // the SDK's default is the same; stated so the menu and Save agree
  SetNewFileDefaults();   // before LoadIni: a key saved in the file wins over these
  SetKeyboardDefaults();  // likewise, and before the SDK reads the file's flat keys
  SwitchWheelOn(paths.config_path);
  LoadIni(base_dir, paths);
  rl_wheel::PrepareProbe();
  // A save that failed half way (ReplaceTextFile). Said at every start until the
  // player has seen to it: which of the two files is the better one is his to say.
  g_saved_beside = NewestSaved(paths.config_path);
  // The game data root: an explicit --game_data_root wins, then game_path; else main.cpp picks the port's own folder
  // (assets beside the exe, or --data_root's game).
  if (paths.game_data_root.empty() && !g_ini_game_path.empty()) {
    std::error_code ec;
    if (std::filesystem::exists(g_ini_game_path, ec)) paths.game_data_root = g_ini_game_path;
    else g_ini_warnings.push_back("[storage] game_path " + rex::path_to_utf8(g_ini_game_path) +
                                  " is not there; the set-up window says so");
  }
}

std::filesystem::path IniGamePath() { return g_ini_game_path; }

void WriteNewFile(const std::filesystem::path& path) { WriteDefaultIni(path); }

void LogWarnings() {
  for (const std::string& note : g_ini_warnings) REXLOG_WARN("rally.ini: {}", note);
  if (!g_ini_note.empty()) REXLOG_WARN("rally.ini: {}", g_ini_note);
  if (!g_saved_beside.empty()) {
    REXLOG_WARN("rally.ini: a save once failed half way: {} holds all the settings of that moment. Rename it to "
                "rally.ini with the game closed, or delete it",
                rex::path_to_utf8(g_saved_beside));
  }
}

int WarningCount() { return int(g_ini_warnings.size()); }

namespace {

std::filesystem::path g_logs_dir;   // KeepLogsIn's; empty: logs beside the executable, which the SDK names

// The logs folder's rally_<digits>.log files by their number; anything else put
// there is not looked at.
std::vector<std::filesystem::path> LogsNewestFirst() {
  const std::filesystem::path folder =
      g_logs_dir.empty() ? rex::filesystem::GetExecutableFolder() / "logs" : g_logs_dir;
  constexpr std::string_view kPrefix = "rally_";
  std::error_code ec;
  std::vector<std::pair<int32_t, std::filesystem::path>> logs;
  for (const auto& entry : std::filesystem::directory_iterator(folder, ec)) {
    if (!entry.is_regular_file(ec) || entry.path().extension() != ".log") continue;
    const std::string stem = rex::path_to_utf8(entry.path().stem());
    if (!stem.starts_with(kPrefix)) continue;
    const std::string_view digits = std::string_view(stem).substr(kPrefix.size());
    if (digits.empty() || digits.find_first_not_of("0123456789") != std::string_view::npos) continue;
    if (const auto number = ParseInt(digits)) logs.emplace_back(*number, entry.path());
  }
  std::sort(logs.begin(), logs.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
  std::vector<std::filesystem::path> paths;
  for (auto& [number, path] : logs) paths.push_back(std::move(path));
  return paths;
}

}  // namespace

// (daytona_recomp's NextLogPath, named as the SDK names the ones beside the executable.)
void KeepLogsIn(const std::filesystem::path& folder) {
  if (!rex::cvar::GetFlagByName("log_file").empty()) return;
  std::error_code ec;
  std::filesystem::create_directories(folder, ec);
  g_logs_dir = folder;
  int next = 1;
  if (const auto logs = LogsNewestFirst(); !logs.empty()) {
    next = ParseInt(rex::path_to_utf8(logs.front().stem()).substr(6)).value_or(0) + 1;
  }
  char name[32];
  std::snprintf(name, sizeof(name), "rally_%03d.log", next);
  // The SDK opens log_file by its narrow name; a folder the code page cannot
  // spell keeps the logs beside the executable instead.
  try {
    SetCvar("log_file", (folder / name).string());
  } catch (const std::exception&) {
    g_logs_dir.clear();
  }
}

std::filesystem::path ThisRunsLog() {
  if (const std::string named = rex::cvar::GetFlagByName("log_file"); !named.empty()) {
    std::error_code ec;
    return std::filesystem::absolute(rex::to_path(named), ec);
  }
  const std::vector<std::filesystem::path> logs = LogsNewestFirst();
  return logs.empty() ? std::filesystem::path() : logs.front();
}

// Every run writes a new logs/rally_NNN.log and nothing removed one.
// (daytona_recomp's PruneOldLogs.)
void RemoveOldLogs() {
  int keep = 20;
  if (const char* v = std::getenv("RL_KEEP_LOGS"); v != nullptr && *v != '\0') keep = std::atoi(v);
  if (keep < 1 || (g_logs_dir.empty() && !rex::cvar::GetFlagByName("log_file").empty())) return;
  const std::vector<std::filesystem::path> logs = LogsNewestFirst();
  std::error_code ec;
  int removed = 0;
  for (size_t i = static_cast<size_t>(keep); i < logs.size(); ++i) {
    if (std::filesystem::remove(logs[i], ec) && !ec) ++removed;
  }
  if (removed > 0) {
    REXLOG_WARN("logs: removed {} old log file(s); the newest {} are kept (RL_KEEP_LOGS=0 keeps them all)", removed,
                keep);
  }
}

void OnPostSetup() {
  // The "vsync" cvar comes with the emulated renderer, which an ordinary build does not have
  // (RALLY_EMULATED_GPU); make one, so that there is a setting of that name in every build.
  if (rex::cvar::GetFlagInfo("vsync") == nullptr) {
    g_native_vsync = g_ini_vsync;
    rex::cvar::FlagEntry entry;
    entry.name = "vsync";
    entry.type = rex::cvar::FlagType::Boolean;
    entry.category = "GPU";
    entry.description = "Show the picture without tearing (read when the game starts)";
    entry.setter = [](std::string_view text) {
      const auto value = ParseBool(text);
      if (!value) return false;
      g_native_vsync = *value;
      return true;
    };
    entry.getter = [] { return std::string(g_native_vsync ? "true" : "false"); };
    entry.lifecycle = rex::cvar::Lifecycle::kRequiresRestart;
    entry.default_value = "true";
    rex::cvar::RegisterFlag(std::move(entry));
  }
  g_cvar_baseline.clear();
  for (const std::string& name : rex::cvar::ListFlags()) g_cvar_baseline[name] = rex::cvar::GetFlagByName(name);
  g_cvar_baseline_taken = true;
}

bool SaveKey(const std::filesystem::path& ini_path, const std::string& section, const std::string& key,
             const std::string& value, std::string* why) {
  std::lock_guard<std::mutex> lock(pmenu::rexglue::IniFileMutex());
  std::string text;
  bool exists = false;
  if (!pmenu::rexglue::ReadWholeFile(ini_path, text, exists)) {
    if (why != nullptr) *why = exists ? "the file cannot be read" : "the file is not there";
    return false;
  }
  pmenu::rexglue::IniSet(text, section, key, value, kFlatMarker);
  return ReplaceTextFile(ini_path, text, why);
}

bool CheckAtStart() { return InForce().check_at_start; }

bool SetCheckAtStart(const std::filesystem::path& ini_path, bool on, std::string* why) {
  InForce().check_at_start = on;
  const char* const value = on ? "true" : "false";
  std::string reason;
  const bool saved = SaveKey(ini_path, "Updates", "check_at_start", value, &reason);
  REXLOG_WARN("rally.ini: check_at_start = {}{}", value, saved ? "" : " could not be saved: " + reason);
  if (!saved && why != nullptr) *why = "rally.ini: " + reason;
  return saved;
}

// "Save to config" of the SDK's settings screen, which only the emulated renderer shows
// (the settings menu writes single keys, see rl_menu_settings.h): each bound
// setting goes back into its own [Section] key (comments and the rest kept), any other
// changed cvar (a rebound key) as a flat line above the first section, which the SDK's own
// LoadConfig reads at start-up.
bool Save(const std::filesystem::path& path, std::string* why) {
  std::lock_guard<std::mutex> lock(pmenu::rexglue::IniFileMutex());
  std::vector<std::string> lines;
  bool crlf = false;
  if (!ReadLines(path, lines, crlf)) {
    REXLOG_ERROR("rally.ini: settings NOT saved to {}: the file cannot be read", rex::path_to_utf8(path));
    if (why != nullptr) *why = "the file cannot be read";
    return false;
  }

  std::map<std::string, std::string> wanted;   // "section.key" -> text; erased as the file is walked
  std::set<std::string> bound_cvars;
  for (const IniBinding& b : kIniBindings) {
    bound_cvars.insert(b.cvar);
    if (b.cvar2 != nullptr) bound_cvars.insert(b.cvar2);
    if (auto value = IniValueFromCvars(b)) wanted[std::string(b.section) + "." + b.key] = std::move(*value);
  }

  std::vector<std::string> out;
  std::string section;
  size_t first_section = std::string::npos;
  bool drop_blank = false;
  std::map<std::string, std::string> flat_in_file;
  for (const std::string& raw : lines) {
    const std::string text = Trim(raw);
    if (text == kFlatMarker) {   // the flat block of an earlier save, regenerated below
      drop_blank = true;
      continue;
    }
    if (drop_blank && text.empty()) {
      drop_blank = false;
      continue;
    }
    const bool in_flat_block = drop_blank;
    drop_blank = false;
    if (text.size() >= 2 && text.front() == '[' && text.back() == ']') {
      section = Lower(Trim(std::string_view(text).substr(1, text.size() - 2)));
      if (first_section == std::string::npos) first_section = out.size();
      out.push_back(raw);
      continue;
    }
    const size_t eq = raw.find('=');
    const bool is_setting = !text.empty() && text.front() != '#' && text.front() != ';' && eq != std::string::npos;
    if (is_setting && section.empty()) {
      drop_blank = in_flat_block;
      flat_in_file[Trim(raw.substr(0, eq))] = raw;
      continue;
    }
    if (is_setting) {
      const std::string id = section + "." + Lower(Trim(raw.substr(0, eq)));
      if (auto it = wanted.find(id); it != wanted.end()) {
        const size_t comment = raw.find_first_of("#;", eq + 1);
        std::string line = raw.substr(0, eq + 1) + (it->second.empty() ? "" : " " + it->second);
        if (comment != std::string::npos) line += "  " + raw.substr(comment);
        out.push_back(std::move(line));
        wanted.erase(it);
        continue;
      }
    }
    out.push_back(raw);
  }

  // Other changed settings, flat. Start-up switches and commands are never kept.
  const auto never_kept = [](const std::string& name, const rex::cvar::FlagEntry& info) {
    if (info.category == "Rally" || info.type == rex::cvar::FlagType::Command) return true;
    if (name.starts_with("video_mode_") && rex::cvar::GetFlagByName(name) == "0") return true;   // "Reset all to defaults"
    if (name == "log_file" && !g_logs_dir.empty()) return true;   // this run's own (KeepLogsIn)
    return name == "plume_vblank_hz";   // the frame-rate mode sets it for itself (when Rally has one)
  };
  std::vector<std::string> flat;
  std::set<std::string> flat_written;
  for (const std::string& name : rex::cvar::ListModifiedFlags()) {
    if (bound_cvars.count(name) != 0) continue;
    const rex::cvar::FlagEntry* info = rex::cvar::GetFlagInfo(name);
    if (info == nullptr || never_kept(name, *info)) continue;
    const std::string now = rex::cvar::GetFlagByName(name);
    const auto in_file = flat_in_file.find(name);
    if (g_cvar_baseline_taken) {
      const auto base = g_cvar_baseline.find(name);
      const bool changed_here = base == g_cvar_baseline.end() || base->second != now;
      if (!changed_here) {
        if (in_file != flat_in_file.end()) {
          flat.push_back(in_file->second);
          flat_written.insert(name);
        }
        continue;
      }
    }
    flat.push_back(name + " = " + now);
    flat_written.insert(name);
  }
  for (const auto& [name, raw] : flat_in_file) {
    if (flat_written.count(name) != 0 || bound_cvars.count(name) != 0) continue;
    const rex::cvar::FlagEntry* info = rex::cvar::GetFlagInfo(name);
    if (info != nullptr && never_kept(name, *info)) continue;
    const auto base = g_cvar_baseline.find(name);
    const bool unchanged = info == nullptr || !g_cvar_baseline_taken || base == g_cvar_baseline.end() ||
                           base->second == rex::cvar::GetFlagByName(name);
    if (unchanged) flat.push_back(raw);
  }
  if (!flat.empty()) {
    flat.insert(flat.begin(), kFlatMarker);
    flat.push_back("");
  }
  out.insert(out.begin() + (first_section == std::string::npos ? out.size() : first_section), flat.begin(),
             flat.end());

  // Bound settings the file lacked: added after the last line of their section, only when
  // not at their default (a new section at the end of the file when it has none).
  const auto last_line_of = [&out](const std::string& wanted_section) {
    size_t last = std::string::npos;
    std::string current;
    for (size_t i = 0; i < out.size(); ++i) {
      const std::string text = Trim(out[i]);
      if (text.size() >= 2 && text.front() == '[' && text.back() == ']') {
        current = Lower(Trim(std::string_view(text).substr(1, text.size() - 2)));
        if (current == wanted_section) last = i;
      } else if (current == wanted_section && !text.empty() && text.front() != '#' && text.front() != ';' &&
                 text.find('=') != std::string::npos) {
        last = i;
      }
    }
    return last;
  };
  for (const auto& [id, value] : wanted) {
    const size_t dot = id.find('.');
    const std::string sec = id.substr(0, dot), key = id.substr(dot + 1);
    bool changed = false;
    for (const IniBinding& b : kIniBindings)
      if (sec == b.section && key == b.key && rex::cvar::HasNonDefaultValue(b.cvar)) changed = true;
    if (!changed) continue;
    if (const size_t at = last_line_of(sec); at != std::string::npos) {
      out.insert(out.begin() + static_cast<std::ptrdiff_t>(at) + 1, key + " = " + value);
      continue;
    }
    out.push_back("");
    std::string title = sec;
    if (!title.empty() && title[0] >= 'a' && title[0] <= 'z') title[0] = static_cast<char>(title[0] - 'a' + 'A');
    out.push_back("[" + title + "]");
    out.push_back(key + " = " + value);
  }

  std::string reason, text;
  for (const std::string& line : out) text += line + (crlf ? "\r\n" : "\n");
  if (!ReplaceTextFile(path, text, &reason)) {
    REXLOG_ERROR("rally.ini: settings NOT saved to {}: {}", rex::path_to_utf8(path), reason);
    if (why != nullptr) *why = std::move(reason);
    return false;
  }
  REXLOG_WARN("rally.ini: settings saved to {}", rex::path_to_utf8(path));
  return true;
}

}  // namespace rl_settings
