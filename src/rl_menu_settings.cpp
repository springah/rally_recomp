// SEGA Rally Online Arcade -- the settings of the in-game menu (rl_menu_settings.h).
//
// One table: a setting as the menu library describes it, plus where its present
// value comes from. The settings that every game on the library has (their words,
// choices, defaults and places in the file) are declared there, in
// common_settings.h; here is only what this game does with a new value.

#include "rl_menu_settings.h"

#include "rl_aspect.h"
#include "rl_frame_rate.h"
#include "rl_hud.h"
#include "rl_menu_keys.h"
#include "rl_menu_wheel.h"
#include "rl_plume.h"
#include "rl_settings.h"

#include <ports_menu_rexglue/common_settings.h>

#include <rex/cvar.h>

#include <cstdlib>
#include <iterator>
#include <utility>

namespace rl_menu {
namespace {

namespace shared = pmenu::rexglue;
using pmenu::Setting;
using shared::Base;
using shared::HostSetting;
using shared::OfCvar;
using shared::Pick;
using shared::Slide;
using shared::Toggle;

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
  all.push_back(shared::FullscreenSetting(host.set_fullscreen));
  all.push_back(shared::WindowSizeSetting(DefaultWindowSize(), host.set_window_size));
  all.push_back(shared::MonitorSetting(host.monitors));
  all.push_back(shared::VsyncSetting({[] { return std::string(rl_plume::Vsync() ? "true" : "false"); },
                                      [](const std::string& v) { rl_plume::SetVsync(v == "true"); }}));
  all.push_back(shared::FrameRateSetting(
      {{"game", "30 in a race (as on the console)"}, {"60", "60"}, {"display", "Match the display"}}, "game",
      "Pictures drawn per second in a race. The game's speed stays the same: a higher rate adds pictures in between.",
      {[] { return rl_frame_rate::Setting(); }, [](const std::string& v) { rl_frame_rate::Set(v); }}));
  all.push_back(shared::InternalResolutionSetting(
      {[] { return ScaleWord(rl_settings::InForce().scale); },
       [](const std::string& v) { rl_settings::PickInternalResolution(v == "window" ? 0 : std::atoi(v.c_str())); }}));
  all.push_back(shared::AntialiasingSetting(
      {[] { return rl_settings::InForce().antialiasing; },
       [](const std::string& v) {
         rl_settings::InForce().antialiasing = v;
         rl_plume::SetAntialiasing(v == "off" ? 1u : uint32_t(std::atoi(v.c_str())));   // the next picture
       }}));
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
  all.push_back(shared::MuteSetting());
  all.push_back(OfCvar(Slide(Base("stick_dead_zone", "Stick dead zone",
                                  "The part around the stick's centre that does nothing. 20 % is the game's own.",
                                  "Controller", "stick_dead_zone"),
                             0, 30, 1, " %", "20"),
                       "stick_dead_zone"));
  all.push_back(shared::StickSpeedSetting());
  all.push_back(shared::KeyRampSetting());
  return all;
}

std::vector<HostSetting> DebugSettings() {
  std::vector<HostSetting> all;
  all.push_back(shared::TextureFilteringSetting([] { return rl_settings::InForce().anisotropic; }));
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
  all.push_back(shared::MenuTextSizeSetting(
      {[] { return rl_settings::InForce().text_size; },
       [](const std::string& v) { rl_settings::InForce().text_size = v; }}));   // read at every picture
  all.push_back(shared::KeyHintsSetting());
  all.push_back(shared::LogDetailSetting());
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
  add(shared::KeySettings(KeyRows()));
  const shared::WheelHost wheel = WheelRows(host.input);
  add(GameWheelSettings(wheel));
  add(DebugSettings());
  all.push_back(shared::WheelLogSetting(wheel));
  all.push_back(shared::StickLogSetting());
  {
    // No row shows this one. It is here so that "Reset all settings" forgets the version the
    // player skipped too, and writes that with the rest.
    Setting s = Pick(Base("skip_version", "Skipped version", "", "Updates", "skip_version"), {{"", "None"}},
                     kFresh.skip_version);
    s.keep_unlisted = true;   // v0.1.8
    s.apply = [](const std::string& v) { rl_settings::InForce().skip_version = v; };
    all.push_back({std::move(s), [] { return rl_settings::InForce().skip_version; }, nullptr});
  }
  return all;
}

}  // namespace rl_menu
