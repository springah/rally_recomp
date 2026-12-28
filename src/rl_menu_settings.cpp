// SEGA Rally Online Arcade -- the settings of the in-game menu (rl_menu_settings.h).
//
// One table: a setting as the menu library describes it, plus where its present
// value comes from.

#include "rl_menu_settings.h"

#include "rl_aspect.h"
#include "rl_frame_rate.h"
#include "rl_hud.h"
#include "rl_menu_keys.h"
#include "rl_menu_wheel.h"
#include "rl_plume.h"
#include "rl_settings.h"

#include <rex/cvar.h>

#include <algorithm>
#include <cstdlib>
#include <iterator>
#include <utility>

namespace rl_menu {
namespace {

using pmenu::Choice;
using pmenu::Setting;
using pmenu::When;
using pmenu::rexglue::Base;
using pmenu::rexglue::Cvar;
using pmenu::rexglue::HostSetting;
using pmenu::rexglue::OfCvar;
using pmenu::rexglue::Pick;
using pmenu::rexglue::Slide;
using pmenu::rexglue::Toggle;

const rl_settings::Picked kFresh;   // as a new rally.ini has them ("Reset all settings")

std::string ScaleWord(int scale) { return scale == 0 ? std::string("window") : std::to_string(scale); }

std::string DefaultWindowSize() {
  const auto* width = rex::cvar::GetFlagInfo("window_width");
  const auto* height = rex::cvar::GetFlagInfo("window_height");
  if (width == nullptr || height == nullptr) return "1920x1080";
  return width->default_value + "x" + height->default_value;   // rl_settings.cpp: another one on a Steam Deck
}

std::vector<HostSetting> DisplaySettings(const SettingsHost& host) {
  std::vector<HostSetting> all;
  {
    Setting s = Toggle(Base("fullscreen", "Fullscreen",
                            "Fullscreen or a window. There is a key for it too: see Keyboard keys under Controls.",
                            "Display", "fullscreen"),
                       "false");
    s.apply = host.set_fullscreen;
    all.push_back(OfCvar(std::move(s), "fullscreen"));
  }
  {
    Setting s = Pick(Base("window_size", "Window size", "The size of the window.", "Display", "resolution"),
                     {{"1280x720", ""}, {"1600x900", ""}, {"1920x1080", ""}, {"2560x1080", ""},
                      {"2560x1440", ""}, {"3440x1440", ""}, {"3840x2160", ""}},
                     DefaultWindowSize(), host.set_window_size ? When::Now : When::NextStart);
    s.keep_unlisted = true;   // any size typed into the file
    // The window (and the menu with it) should not jump through every size on the
    // way to the wanted one.
    s.settle = 0.6f;
    s.apply = host.set_window_size;
    // (The two SDK settings are read when the game starts and are not written
    // here: the console's video mode is worked out from them, see window_size.h in
    // the library.)
    all.push_back({std::move(s), [] { return Cvar("window_width") + "x" + Cvar("window_height"); }, nullptr});
  }
  {
    std::vector<Choice> which{{"0", "Default"}};
    for (int i = 1; i <= std::max(host.monitors, 1); ++i) which.push_back({std::to_string(i), ""});
    Setting s = Pick(Base("monitor", "Monitor", "Which screen the game opens on.", "Display", "monitor"),
                     std::move(which), "0", When::NextStart);
    s.keep_unlisted = true;   // a monitor that is not plugged in now
    all.push_back(OfCvar(std::move(s), "monitor"));
  }
  {
    // (Only what always holds: the row "V-Sync now" says it when a screen cannot, rl_menu.cpp.)
    Setting s = Toggle(Base("vsync", "V-Sync", "No tearing, where the screen can do that without waiting.", "Display",
                            "vsync"),
                       "true");
    s.apply = [](const std::string& v) {
      rex::cvar::SetFlagByName("vsync", v);
      rl_plume::SetVsync(v == "true");   // taken up at the next picture
    };
    all.push_back({std::move(s), [] { return std::string(rl_plume::Vsync() ? "true" : "false"); }, nullptr});
  }
  {
    Setting s = Pick(Base("frame_rate", "Frame rate",
                          "Pictures drawn per second in a race. The game's speed stays the same: a higher rate adds "
                          "pictures in between.",
                          "Display", "refresh_rate"),
                     {{"game", "30 in a race (as on the console)"}, {"60", "60"}, {"display", "Match the display"}},
                     "game");
    s.keep_unlisted = true;   // 61 to 480, typed into the file
    s.unlisted_label = [](const std::string& v) { return v + " pictures a second"; };
    s.apply = [](const std::string& v) { rl_frame_rate::Set(v); };
    all.push_back({std::move(s), [] { return rl_frame_rate::Setting(); }, nullptr});
  }
  {
    Setting s = Pick(Base("internal_resolution", "Internal resolution",
                          "How sharply the game is drawn. Higher needs a faster graphics card. Window size draws it for "
                          "the window's own pixels.",
                          "Graphics", "internal_resolution_scale"),
                     {{"window", "Window size"}, {"1", "1x (720p)"}, {"2", "2x (1440p)"}, {"3", "3x (4K)"},
                      {"4", "4x"}, {"5", "5x"}, {"6", "6x"}},
                     ScaleWord(kFresh.scale));
    s.apply = [](const std::string& v) {
      rl_settings::PickInternalResolution(v == "window" ? 0 : std::atoi(v.c_str()));
    };
    all.push_back({std::move(s), [] { return ScaleWord(rl_settings::InForce().scale); }, nullptr});
  }
  {
    Setting s = Pick(Base("antialiasing", "Antialiasing",
                          "Smooths the edges of the 3D picture. Higher needs a faster graphics card.", "Graphics",
                          "antialiasing"),
                     {{"off", "Off"}, {"2", "2x"}, {"4", "4x (as on the console)"}, {"8", "8x"}}, kFresh.antialiasing);
    s.apply = [](const std::string& v) {
      rl_settings::InForce().antialiasing = v;
      rl_plume::SetAntialiasing(v == "off" ? 1u : uint32_t(std::atoi(v.c_str())));   // the next picture
    };
    all.push_back({std::move(s), [] { return rl_settings::InForce().antialiasing; }, nullptr});
  }
  {
    Setting s = Pick(Base("aspect_ratio", "Aspect ratio",
                          "The shape of the picture. A wider one shows more of the track, it does not stretch.",
                          "Graphics", "aspect_ratio"),
                     {{"16:9", ""}, {"auto", "Same as the window"}, {"16:10", ""}, {"21:9", ""}, {"32:9", ""},
                      {"4:3", ""}},
                     rl_settings::NewFileAspect());
    s.keep_unlisted = true;   // 3440:1440, 2.37 ...
    s.apply = [](const std::string& v) { rl_aspect::Pick(v); };   // taken up at the game's next frame
    all.push_back({std::move(s), [] { return rl_aspect::Setting(); }, nullptr});
  }
  {
    Setting s = Pick(Base("hud_position", "HUD position",
                          "Where the race HUD sits on a picture wider than 16:9. At the edges the race times go left, "
                          "position, lap and the rev counter right.",
                          "Graphics", "hud_position"),
                     {{"centre", "Centre"}, {"edges", "Edges of the screen"}}, "centre");
    s.apply = [](const std::string& v) { rl_hud::Pick(v); };
    all.push_back({std::move(s), [] { return rl_hud::Setting(); }, nullptr});
  }
  return all;
}

std::vector<HostSetting> SoundAndControlsSettings() {
  std::vector<HostSetting> all;
  all.push_back(OfCvar(Toggle(Base("mute", "Mute", "No sound at all.", "", "audio_mute"), "false"), "audio_mute"));
  all.push_back(OfCvar(Slide(Base("stick_dead_zone", "Stick dead zone",
                                  "The part around the stick's centre that does nothing. 20 % is the game's own.",
                                  "Controller", "stick_dead_zone"),
                             0, 30, 1, " %", "20"),
                       "stick_dead_zone"));
  all.push_back(OfCvar(Pick(Base("stick_speed", "Stick speed", "How fast the steering follows the stick.",
                                 "Controller", "stick_speed"),
                            {{"slower", "Slower"}, {"game", "Game"}, {"faster", "Faster"}, {"fastest", "Fastest"}},
                            "game"),
                       "stick_speed"));
  all.push_back(OfCvar(Slide(Base("key_ramp", "Key steering ramp",
                                  "How long a held steering key takes to reach full lock.", "", "mnk_stick_ramp_ms"),
                             0, 1000, 10, " ms", "120"),
                       "mnk_stick_ramp_ms"));
  return all;
}

std::vector<HostSetting> DebugSettings() {
  std::vector<HostSetting> all;
  {
    Setting s = Pick(Base("texture_filtering", "Texture filtering",
                          "How sharp the road stays in the distance. Game is what the game asks for.", "Graphics",
                          "anisotropic_filtering"),
                     {{"app", "Game"}, {"off", "Off"}, {"2", "2x"}, {"4", "4x"}, {"8", "8x"}, {"16", "16x"}},
                     kFresh.anisotropic, When::NextStart);
    s.keep_unlisted = true;   // 12, typed into the file
    s.unlisted_label = [](const std::string& v) { return v + "x"; };
    all.push_back({std::move(s), [] { return rl_settings::InForce().anisotropic; }, nullptr});
  }
  {
    Setting s = Toggle(Base("console_colours", "Console colours",
                            "The lighter middle tones the console sends to a TV. Off is darker, as the game draws it.",
                            "Graphics", "gamma_ramp"),
                       kFresh.gamma_ramp ? "true" : "false");
    s.apply = [](const std::string& v) {
      rl_settings::InForce().gamma_ramp = v == "true";
      rl_plume::SetGammaRamp(v == "true");   // read at every picture
    };
    all.push_back({std::move(s), [] { return std::string(rl_settings::InForce().gamma_ramp ? "true" : "false"); },
                   [](const std::string& v) { return std::string(v == "true" ? "on" : "off"); }});
  }
  {
    Setting s = Pick(Base("menu_text_size", "Menu text size", "The size of this menu's text.", "Display",
                          "settings_text_size"),
                     {{"normal", "Normal"}, {"large", "Large"}, {"larger", "Larger"}}, kFresh.text_size);
    s.apply = [](const std::string& v) { rl_settings::InForce().text_size = v; };   // read at every picture
    all.push_back({std::move(s), [] { return rl_settings::InForce().text_size; }, nullptr});
  }
  all.push_back(OfCvar(Toggle(Base("key_hints", "Key hints at start",
                                   "Shows the useful keys for ten seconds when the game starts.", "Display",
                                   "startup_hint"),
                              "true", When::NextStart),
                       "show_startup_hints"));
  all.push_back(OfCvar(Pick(Base("log_level", "Log detail", "How much is written to the log.", "Diagnostics",
                                 "log_level"),
                            {{"off", "Off"}, {"critical", "Critical"}, {"error", "Errors"}, {"warn", "Warnings"},
                             {"info", "Info"}, {"debug", "Debug"}, {"trace", "Trace"}},
                            "warn"),
                       "log_level"));
  return all;
}

}  // namespace

std::vector<HostSetting> Settings(const SettingsHost& host) {
  std::vector<HostSetting> all;
  const auto add = [&all](std::vector<HostSetting> more) {
    all.insert(all.end(), std::make_move_iterator(more.begin()), std::make_move_iterator(more.end()));
  };
  add(DisplaySettings(host));
  add(SoundAndControlsSettings());
  // (The keys' defaults are the ones they have in this run: SetKeyboardDefaults in rl_settings.cpp.)
  add(pmenu::rexglue::KeySettings(KeyRows()));
  const pmenu::rexglue::WheelHost wheel = WheelRows(host.input);
  add(GameWheelSettings(wheel));
  add(DebugSettings());
  all.push_back(pmenu::rexglue::WheelLogSetting(wheel));
  all.push_back(OfCvar(Toggle(Base("stick_log", "Stick log",
                                   "Logs what the game makes of the stick, and what the stick settings did.",
                                   "Diagnostics", "stick_log"),
                              "false"),
                       "stick_log"));
  return all;
}

}  // namespace rl_menu
