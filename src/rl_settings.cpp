// rally.ini: the player's settings file, with the same sections, key names and
// meanings as daytona_recomp's daytona.ini for the settings this port has
// today, so that the two ports share them and later features land on the same
// keys:
//   [Display]     resolution, fullscreen, monitor, vsync, startup_hint
//   [Graphics]    internal_resolution_scale, aspect_ratio, anisotropic_filtering
//   [Wheel]       enabled
//   [Storage]     cache_path, user_data_path, game_path
//   [Diagnostics] log_level, log_max_files, log_max_file_size_mb
// A key the port does not act on is not in the template.
//
// Each key becomes an SDK setting (rex/cvar.h), which is what the F4 screen
// shows and edits; "Save to config" there writes each one back into its own
// [Section], keeping the file's comments. The SDK's own reader takes only the
// lines above the first section, so the two never apply the same line.
//
// Ported from daytona_recomp's src/main.cpp.

#include "rl_settings.h"
#include "rl_aspect.h"
#include "rl_plume.h"
#include "rl_frame_rate.h"
#include "rl_settings_rows.h"

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/logging/api.h>
#include <rex/rex_app.h>   // rex::PathConfig

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <map>
#include <optional>
#include <set>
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

// ------------------------------------------------------------------ the template
// What a new file holds. The comments are daytona.ini's words where the meaning is the same.

bool OnSteamDeck() {
  const char* deck = std::getenv("SteamDeck");
  return deck != nullptr && deck[0] == '1';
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
       << (deck ? "resolution = 1280x800\n" : "resolution = 1280x720\n")
       << "fullscreen = false\n"
       << "monitor = 0\n"
       << "# true shows the picture without tearing; it does not slow the game.\n"
       << "# Read when the game starts.\n"
       << "vsync = true\n"
       << "# Pictures per second. game = what the game itself does (60 in the menus,\n"
       << "# 30 in a race), 60 = 60 in a race too, display = as many as the display\n"
       << "# shows, or a number from 61 to 480. The race keeps its speed.\n"
       << "refresh_rate = game\n"
       << "# The size of the text in the F4 settings: normal, large or larger. Can also be\n"
       << "# changed in the F4 settings, at once.\n"
       << "settings_text_size = normal\n"
       << "# true shows the keys worth knowing (settings, fullscreen) for ten seconds\n"
       << "# when the game starts.\n"
       << "startup_hint = true\n"
       << "\n"
       << "[Graphics]\n"
       << "# The game is drawn at 1280x720 times this, then scaled to the window:\n"
       << "# 1 = 1280x720 (as on the console), 2 = 2560x1440, 3 = 3840x2160 (4K),\n"
       << "# up to 6. Or `window`: the number nearest to the window's own size,\n"
       << "# following the window when it is resized or goes fullscreen. The F4\n"
       << "# settings change it at once.\n"
       << "internal_resolution_scale = 1\n"
       << "# The shape of the picture: 16:9 (as on the console), 16:10, 21:9, 32:9, 4:3,\n"
       << "# any width:height from 4:3 to 32:9, or auto (the shape of the window). A\n"
       << "# wider setting shows MORE of the track to the sides, not a stretched\n"
       << "# picture. For now the HUD and the menus are stretched sideways with it.\n"
       << "# The F4 settings change it at once.\n"
       << "aspect_ratio = 16:9\n"
       << "# How textures seen at a slant are filtered: app (what the game asks for), off,\n"
       << "# or 2, 4, 8, 16 for every texture. Higher keeps the road and distant ground\n"
       << "# sharper. Read when the game starts.\n"
       << "anisotropic_filtering = app\n"
       << "\n"
       << "[Wheel]\n"
       << "# true gives a steering wheel the game finds to player 1. Off for now: this\n"
       << "# port has not been tried with a wheel yet. (Have the wheel plugged in\n"
       << "# before the game starts.)\n"
       << "enabled = false\n"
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
       << "[Diagnostics]\n"
       << "log_level = warn\n"
       << "log_max_files = 5\n"
       << "log_max_file_size_mb = 5\n";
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

// Settings as a NEW file has them: "Reset all to defaults" in F4 goes back to the
// SDK default of each setting, and for these the SDK's is not what a new file has.
void SetNewFileDefaults() {
  static constexpr std::pair<const char*, const char*> kDefaults[] = {
      {"fullscreen", "false"},      {"present_safe_area_x", "100"}, {"present_safe_area_y", "100"},
      {"log_level", "warn"},        {"log_max_files", "5"},
  };
  for (const auto& [name, value] : kDefaults) rex::cvar::SetDefault(name, value);
  const bool deck = OnSteamDeck();
  rex::cvar::SetDefault("window_width", "1280");
  rex::cvar::SetDefault("window_height", deck ? "800" : "720");
  // The SDK gives a steering wheel it finds to player 1 (sdl_wheel.cpp, "wheel"
  // on by default), and nothing in this port has been tried with a wheel yet: a
  // wheel owner could get a player 1 that does not drive. Off until one has been
  // checked; [Wheel] enabled = true in rally.ini, or the F4 screen's "wheel"
  // row, turns it on.
  rex::cvar::SetDefault("wheel", "false");
}

// The port's own default keys, the same as daytona_recomp's (its
// SetKeyboardDefaults) so the two ports feel the same on a keyboard. The SDK's
// keyboard-as-a-controller layout is a generic one: its accelerator and brake
// are the mouse buttons, and nothing in it says "racing game". The F4 settings
// still rebind every one of them, "Reset all to defaults" comes back to these,
// and a key saved in rally.ini keeps its saved value (these are set before the
// file is read).
//
// The pad's controls that are known: the left stick steers, RT accelerates, LT
// brakes, A confirms in the menus, B goes back, Start starts and pauses. What
// the game does with X, Y, the shoulders, the D-pad and Back is not written down
// here; those keep Daytona's keys (in Daytona X / A / Y / B are gears 1 to 4, the
// shoulders shift down and up, the D-pad picks the camera).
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
  SetTextSizeFromIni(ini_value("display.settings_text_size"));   // also reads its test switch
  if (const std::string* text = ini_value("display.refresh_rate")) {
    if (!rl_frame_rate::Set(*text))
      NoteBadIniValue("display.refresh_rate", *text, "game, 60, display or a number from 61 to 480");
  }

  // [Graphics]
  if (const std::string* text = ini_value("graphics.internal_resolution_scale");
      !SetInternalResolutionFromIni(text)) {
    NoteBadIniValue("graphics.internal_resolution_scale", *text, "a whole number from 1 to 6, or window");
  }
  // Also reads RL_ASPECT, the test switch, when the file has no key.
  if (const std::string* text = ini_value("graphics.aspect_ratio"); !rl_aspect::SetFromIni(text)) {
    NoteBadIniValue("graphics.aspect_ratio", *text, "W:H, a number or auto, from 4:3 to 32:9");
  }

  if (const std::string* text = ini_value("graphics.anisotropic_filtering")) {
    const std::string word = Lower(Trim(*text));
    const auto number = ParseInt(word);
    if (word == "app") rl_plume::SetAnisotropicFiltering(-1);
    else if (word == "off" || (number && *number <= 1)) rl_plume::SetAnisotropicFiltering(0);
    else if (number && *number <= 16) rl_plume::SetAnisotropicFiltering(*number);
    else NoteBadIniValue("graphics.anisotropic_filtering", *text, "app, off, 2, 4, 8 or 16");
  }

  // [Wheel]
  if (auto v = ini_bool("wheel.enabled")) SetCvarBool("wheel", *v);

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

  // [Diagnostics]
  ini_word("diagnostics.log_level", "log_level");
  if (auto v = ini_int("diagnostics.log_max_files")) SetCvarInt("log_max_files", ClampInt(*v, 1, 50));
  if (auto v = ini_int("diagnostics.log_max_file_size_mb"))
    SetCvarInt("log_max_file_size_mb", ClampInt(*v, 1, 256));
}

// ------------------------------------------------------------------ writing

bool ReplaceTextFile(const std::filesystem::path& path, const std::vector<std::string>& lines, bool crlf,
                     std::string* why) {
  const auto fail = [why](std::string text) {
    if (why != nullptr) *why = std::move(text);
    return false;
  };
  std::error_code ec;
  std::filesystem::path target = path;
  if (std::filesystem::is_symlink(target, ec)) {
    if (auto real = std::filesystem::weakly_canonical(target, ec); !ec && !real.empty()) target = std::move(real);
  }
  if (std::filesystem::exists(target, ec)) {
    std::ofstream probe(target, std::ios::binary | std::ios::app);
    if (!probe) return fail("the file cannot be written (is it read-only?)");
  }
  std::filesystem::path tmp = target;
  tmp += ".tmp";
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) return fail("its folder cannot be written");
    for (const std::string& line : lines) out << line << (crlf ? "\r\n" : "\n");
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
  for (int attempt = 0;; ++attempt) {
    std::filesystem::rename(tmp, target, ec);
    if (!ec) return true;
    if (attempt == 4) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  const std::string reason = ec.message();
  {
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    if (out) {
      for (const std::string& line : lines) out << line << (crlf ? "\r\n" : "\n");
      out.flush();
    }
    if (!out) {
      out.close();
      std::filesystem::remove(tmp, ec);
      return fail("the new file could not take its place (" + reason + ") and the file could not be rewritten in place");
    }
  }
  std::filesystem::remove(tmp, ec);
  return true;
}

void ReadLines(const std::filesystem::path& path, std::vector<std::string>& lines, bool& crlf) {
  std::ifstream in(path, std::ios::binary);
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') {
      crlf = true;
      line.pop_back();
    }
    lines.push_back(std::move(line));
  }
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
    {"display", "refresh_rate", "refresh_rate", nullptr},
    {"wheel", "enabled", "wheel", nullptr},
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

constexpr const char* kFlatMarker = "# Changed in the in-game settings overlay (read at startup)";

// Every setting's value when the game started: a Save keeps a setting that has no
// [Section] key only when it changed since.
std::map<std::string, std::string> g_cvar_baseline;
bool g_cvar_baseline_taken = false;

}  // namespace

// ---------------------------------------------------------------------------- public

void ConfigurePaths(const std::filesystem::path& base_dir, rex::PathConfig& paths) {
  paths.cache_root = base_dir / "cache";   // before the ini: a key saved there wins
  paths.config_path = base_dir / "rally.ini";   // the SDK's default is the same; stated so the F4 screen and Save agree
  SetNewFileDefaults();   // before LoadIni: a key saved in the file wins over these
  SetKeyboardDefaults();  // likewise, and before the SDK reads the file's flat keys
  LoadIni(base_dir, paths);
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
}

void OnPostSetup() {
  // Under --gpu_plugin=plume the emulated renderer's "vsync" cvar may not exist (Linux
  // builds load it as a plugin only); make one so the F4 VSync row has something to edit and
  // Save writes it to [Display] vsync.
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
  // The frame rate: a setting of this port, shown on the F4 screen and kept in
  // [Display] refresh_rate. It takes effect at the next picture.
  if (rex::cvar::GetFlagInfo("refresh_rate") == nullptr) {
    rex::cvar::FlagEntry entry;
    entry.name = "refresh_rate";
    entry.type = rex::cvar::FlagType::String;
    entry.category = "GPU";
    entry.description = "Pictures per second: game (60 in the menus, 30 in a race), 60, display, or a "
                        "number from 61 to 480. The race keeps its speed.";
    entry.setter = [](std::string_view text) { return rl_frame_rate::Set(text); };
    entry.getter = [] { return rl_frame_rate::Setting(); };
    entry.lifecycle = rex::cvar::Lifecycle::kHotReload;
    entry.default_value = "game";
    rex::cvar::RegisterFlag(std::move(entry));
  }
  g_cvar_baseline.clear();
  for (const std::string& name : rex::cvar::ListFlags()) g_cvar_baseline[name] = rex::cvar::GetFlagByName(name);
  g_cvar_baseline_taken = true;
}

bool SaveKey(const std::filesystem::path& ini_path, const std::string& section, const std::string& key,
             const std::string& value) {
  std::vector<std::string> lines;
  bool crlf = false;
  if (!std::filesystem::exists(ini_path)) return false;
  ReadLines(ini_path, lines, crlf);
  const std::string wanted_section = Lower(section);
  const std::string wanted_key = Lower(key);
  const std::string wanted = value.empty() ? key + " =" : key + " = " + value;
  std::ptrdiff_t key_line = -1, last_used = -1;
  bool in_section = false;
  for (size_t i = 0; i < lines.size(); ++i) {
    const std::string text = Trim(lines[i]);
    if (text.size() >= 2 && text.front() == '[' && text.back() == ']') {
      in_section = last_used < 0 && Lower(Trim(std::string_view(text).substr(1, text.size() - 2))) == wanted_section;
      if (in_section) last_used = std::ptrdiff_t(i);
      continue;
    }
    if (!in_section || text.empty()) continue;
    last_used = std::ptrdiff_t(i);
    if (text.front() == '#' || text.front() == ';') continue;
    const size_t eq = text.find('=');
    if (eq != std::string::npos && Lower(Trim(std::string_view(text).substr(0, eq))) == wanted_key)
      key_line = std::ptrdiff_t(i);
  }
  if (key_line >= 0) lines[size_t(key_line)] = wanted;
  else if (last_used >= 0) lines.insert(lines.begin() + last_used + 1, wanted);
  else {
    if (!lines.empty() && !lines.back().empty()) lines.emplace_back();
    lines.push_back("[" + section + "]");
    lines.push_back(wanted);
  }
  return ReplaceTextFile(ini_path, lines, crlf, nullptr);
}

// The F4 "Save to config": each bound
// setting goes back into its own [Section] key (comments and the rest kept), any other
// changed cvar (a rebound key) as a flat line above the first section, which the SDK's own
// LoadConfig reads at start-up.
bool Save(const std::filesystem::path& path, std::string* why) {
  std::vector<std::string> lines;
  bool crlf = false;
  ReadLines(path, lines, crlf);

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

  std::string reason;
  if (!ReplaceTextFile(path, out, crlf, &reason)) {
    REXLOG_ERROR("rally.ini: settings NOT saved to {}: {}", rex::path_to_utf8(path), reason);
    if (why != nullptr) *why = std::move(reason);
    return false;
  }
  REXLOG_WARN("rally.ini: settings saved to {}", rex::path_to_utf8(path));
  return true;
}

}  // namespace rl_settings
