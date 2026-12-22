// SEGA Rally Online Arcade -- the F4 settings screen, tidied for a player: which of
// the SDK's settings are hidden or advanced, their labels, and the rows of this
// port's own. Ported from daytona_recomp's src/main.cpp ("The F4 overlay, tidied
// for a player" and "The settings' text size"); the wording of the labels and tips
// is the same as there, so the two ports look alike.

#include "rl_settings_rows.h"
#include "rl_aspect.h"
#include "rl_frame_rate.h"
#include "rl_plume.h"
#include "rl_settings.h"

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ui/overlay/settings_overlay.h>

#include <imgui.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cfloat>
#include <cstdlib>
#include <string>
#include <iterator>
#include <optional>
#include <utility>

namespace rl_settings {
namespace {

// The wheel settings are the SDK's, and exist in this port's SDK copy, but nothing
// in rally_recomp has been checked to read a wheel. Off: they stay as the SDK lists
// them. Turn on once a wheel is known to work here.
constexpr bool kIncludeWheelCvars = false;

// ------------------------------------------------------------------ hidden / advanced / labels

// Not listed in either view. resolution: the SDK's preset row sets the GAME's video
// mode along with the window, and the game's must stay 1280x720; the Window size row
// below sets the window alone. plume_vblank_hz: the Frame rate row sets it for itself.
// refresh_rate: the Frame rate row below.
// wheel_force_feedback_reverse: retired. wheel_dry_run: ticked by hand with no wheel it
// makes player 1 a wheel nobody is holding. log_test_*: the SDK's switches for testing
// its background log writer.
bool OverlayHidesCvar(std::string_view name) {
  return name == "resolution" || name == "plume_vblank_hz" || name == "refresh_rate" || name == "wheel_force_feedback_reverse" ||
         name == "wheel_dry_run" || name == "log_test_write_delay_ms" ||
         name == "log_test_error_after_lines";
}

// Still there with "Show advanced settings" on. The window rows repeat the Display
// section; overlay_scale does nothing while the overlay has its own font; the rest
// are plumbing a player has no reason to touch.
bool OverlayCvarIsAdvanced(std::string_view name) {
  static constexpr std::string_view kAdvanced[] = {
      "audio_maxqframes", "audio_pace_callbacks", "ffmpeg_verbose", "input_backend", "guide_button",
      "log_async",
      "mnk_user_index",   "mnk_sensitivity",      "mnk_mouse_capture", "hid_mappings_file",
      "window_width",     "window_height",        "fullscreen",    "overlay_scale",
  };
  static constexpr std::string_view kWheelAdvanced[] = {
      "wheel_device", "wheel_steering_axis", "wheel_accelerator_axis", "wheel_brake_axis",
      "wheel_buttons", "wheel_log",
  };
  if (std::find(std::begin(kAdvanced), std::end(kAdvanced), name) != std::end(kAdvanced)) return true;
  return kIncludeWheelCvars &&
         std::find(std::begin(kWheelAdvanced), std::end(kWheelAdvanced), name) != std::end(kWheelAdvanced);
}

// The answer must stay valid after the call: string literals do.
std::string_view OverlayCvarLabel(std::string_view name) {
  if (name == "audio_mute") return "Mute audio";
  if (name == "mnk_mode") return "Keyboard as a controller";
  if (name == "mnk_stick_ramp_ms") return "Steering key ramp (ms)";
  if (name == "show_startup_hints") return "Key hints at start";
  if (name == "monitor") return "Monitor";
  if (kIncludeWheelCvars) {
    if (name == "wheel_log") return "Wheel log";
    if (name == "wheel") return "Steering wheel";
    if (name == "wheel_rotation") return "Wheel rotation (degrees)";
    if (name == "wheel_force_feedback") return "Wheel force feedback";
    if (name == "wheel_force_feedback_strength") return "Force feedback strength (%)";
    if (name == "wheel_force_feedback_flip_push") return "Turn collision push around";
    if (name == "wheel_force_feedback_centring") return "Centring spring strength (%)";
    if (name == "wheel_force_feedback_dead_zone") return "Centre dead zone (%)";
    if (name == "wheel_force_feedback_light_steering") return "Light steering while driving";
  }
  return {};
}

// ------------------------------------------------------------------ settings text size

// 0 normal, 1 large, 2 larger. Read on the render thread every frame, set on the UI
// thread by the row, so atomic.
std::atomic<int> g_text_steps{0};
std::optional<int> g_file_text_steps;   // what rally.ini holds (nullopt: no such key); written on the main thread
std::atomic<bool> g_fonts_ready{false};

// The internal resolution: 1 to 6 times the game's 720 lines, or 0 for the
// window's. Not an SDK setting either; the renderer is told directly.
std::atomic<int> g_scale_pick{1};
std::optional<int> g_file_scale;   // what rally.ini holds (nullopt: no such key)

std::string ScaleName(int scale) { return scale <= 0 ? std::string("window") : std::to_string(scale); }
}  // namespace
void PickInternalResolution(int scale);
namespace {

constexpr const char* kTextSizeNames[] = {"normal", "large", "larger"};

int TextSizeFromName(std::string_view text) {
  // Anything but large / larger is normal, as in daytona_recomp.
  const size_t first = text.find_first_not_of(" \t");
  const size_t last = text.find_last_not_of(" \t");
  std::string name = first == std::string_view::npos ? std::string() : std::string(text.substr(first, last - first + 1));
  std::transform(name.begin(), name.end(), name.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return name == "larger" ? 2 : name == "large" ? 1 : 0;
}

// ------------------------------------------------------------------ the Display rows

void DrawOverlayDisplayRows() {
  const auto row = [](const char* label, const char* tip) {
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tip);
    ImGui::TableNextColumn();
    ImGui::SetNextItemWidth(-FLT_MIN);
  };

  {
    static constexpr const char* kSizes[] = {"1280x720",  "1600x900",  "1920x1080", "2560x1080",
                                             "2560x1440", "3440x1440", "3840x2160"};
    const std::string w = rex::cvar::GetFlagByName("window_width");
    const std::string h = rex::cvar::GetFlagByName("window_height");
    const bool unset = w.empty() || w == "0" || h.empty() || h == "0";
    const std::string current = unset ? std::string("(default)") : w + "x" + h;
    row("Window size", "The window's size when the game starts\n[Requires restart to take effect]");
    if (ImGui::BeginCombo("##rl_window_size", current.c_str())) {
      bool listed = false;
      for (const char* size : kSizes) {
        const bool selected = current == size;
        listed = listed || selected;
        if (ImGui::Selectable(size, selected)) {
          const std::string text(size);
          const size_t x = text.find('x');
          rex::cvar::SetFlagByName("window_width", text.substr(0, x));
          rex::cvar::SetFlagByName("window_height", text.substr(x + 1));
        }
        if (selected) ImGui::SetItemDefaultFocus();
      }
      if (!listed) ImGui::Selectable(current.c_str(), true);   // a size typed into the ini
      ImGui::EndCombo();
    }
  }

  if (g_fonts_ready.load()) {
    // Takes effect at once (the font picker reads the pick every frame).
    static constexpr std::pair<const char*, const char*> kSizes[] = {
        {"normal", "Normal"}, {"large", "Large"}, {"larger", "Larger"}};
    const int steps = g_text_steps.load();
    // Daytona's tip also says the text grows by itself when the window is shown
    // smaller than it is; that rule (Steam Deck, Linux) is not in this port yet.
    row("Settings text size",
        "The size of the text in these settings. It stops growing where the settings\n"
        "would no longer fit in the window. Takes effect at once.");
    if (ImGui::BeginCombo("##rl_text_size", kSizes[steps].second)) {
      for (int i = 0; i < 3; ++i) {
        const bool selected = i == steps;
        if (ImGui::Selectable(kSizes[i].second, selected)) g_text_steps.store(i);
        if (selected) ImGui::SetItemDefaultFocus();
      }
      ImGui::EndCombo();
    }
  }

  if (rl_plume::Enabled()) {
    static constexpr const char* kScales[] = {"1x  (720p, as on the console)", "2x  (1440p)", "3x  (2160p, 4K)",
                                              "4x  (2880p)",                   "5x  (3600p)", "6x  (4320p)"};
    static constexpr const char* kWindow = "Window size  (follows the window)";
    const int scale = g_scale_pick.load();
    row("Internal resolution",
        "How sharply the game is drawn: 720 lines times a number, then scaled to the\n"
        "window. Window size picks the number nearest to the window's own size and\n"
        "follows the window when it is resized or goes fullscreen. Higher needs a\n"
        "faster graphics card. Takes effect at once.");
    const char* shown = scale <= 0 ? kWindow : kScales[std::clamp(scale, 1, 6) - 1];
    if (ImGui::BeginCombo("##rl_scale", shown)) {
      if (ImGui::Selectable(kWindow, scale <= 0)) PickInternalResolution(0);
      if (scale <= 0) ImGui::SetItemDefaultFocus();
      for (int n = 1; n <= 6; ++n) {
        const bool selected = n == scale;
        if (ImGui::Selectable(kScales[n - 1], selected)) PickInternalResolution(n);
        if (selected) ImGui::SetItemDefaultFocus();
      }
      ImGui::EndCombo();
    }
    uint32_t drawn_w = 0, drawn_h = 0;
    rl_plume::InternalSize(drawn_w, drawn_h);
    ImGui::TextDisabled("drawn at %u x %u", drawn_w, drawn_h);
  }

  if (rl_plume::Enabled()) {
    // Daytona's row, with this port's shapes. Takes effect at once (the game's
    // camera at its next projection, the renderer at its next frame).
    static constexpr std::pair<const char*, const char*> kShapes[] = {
        {"16:9", "16:9  (as on the console)"}, {"16:10", "16:10"}, {"21:9", "21:9"}, {"32:9", "32:9"},
        {"4:3", "4:3"},                        {"auto", "Window  (the window's shape)"}};
    const std::string picked = rl_aspect::Setting();
    std::string shown = picked;   // a shape typed into the ini (3440:1440, 2.37 ...) is shown as it is
    for (const auto& [value, label] : kShapes) {
      if (picked == value) shown = label;
    }
    row("Aspect ratio",
        "The picture's shape. 16:9 is the console's. Window takes the shape of the\n"
        "window (the monitor's when fullscreen) and follows it when the window is\n"
        "resized. A wider shape shows more of the track to the sides, a narrower one\n"
        "less; nothing in the 3D is stretched. For now the HUD and the menus are\n"
        "stretched with the picture. Takes effect at once.");
    if (ImGui::BeginCombo("##rl_aspect", shown.c_str())) {
      for (const auto& [value, label] : kShapes) {
        const bool selected = picked == value;
        if (ImGui::Selectable(label, selected)) rl_aspect::Pick(value);
        if (selected) ImGui::SetItemDefaultFocus();
      }
      ImGui::EndCombo();
    }
  }

  if (rl_plume::Enabled()) {
    // Takes effect at once, so the settings can be compared while driving.
    const int display_hz = rl_frame_rate::DisplayRate();
    const std::string match = display_hz > 0 ? "Match the display (" + std::to_string(display_hz) + " Hz)"
                                             : std::string("Match the display");
    const auto label = [&](const std::string& rate) {
      if (rate == "game") return std::string("30 in a race (as on the console)");
      if (rate == "60") return std::string("60");
      if (rate == "display") return match;
      return rate + " pictures a second";
    };
    const std::string picked = rl_frame_rate::Setting();
    row("Frame rate",
        "How many pictures a second are drawn in a race. The race always runs at its\n"
        "normal speed; a higher setting draws more pictures of it. The menus draw 60,\n"
        "or more with a setting above 60. Takes effect at once.");
    if (ImGui::BeginCombo("##rl_rate", label(picked).c_str())) {
      bool listed = false;
      for (const char* rate : {"game", "60", "display"}) {
        const bool selected = picked == rate;
        listed = listed || selected;
        if (ImGui::Selectable(label(rate).c_str(), selected)) rl_frame_rate::Set(rate);
        if (selected) ImGui::SetItemDefaultFocus();
      }
      if (!listed) ImGui::Selectable(label(picked).c_str(), true);   // a number typed into the ini
      ImGui::EndCombo();
    }
    if (picked == "display" && display_hz > 0 && rl_frame_rate::Rate() == 60) {
      ImGui::TextDisabled("this display shows 60 or fewer, so 60 are drawn");
    }
  }
}

}  // namespace

// ---------------------------------------------------------------------------- public

void InstallOverlayRows() {
  rex::ui::SetSettingsOverlayHiddenCvars(&OverlayHidesCvar);
  rex::ui::SetSettingsOverlayAdvancedCvars(&OverlayCvarIsAdvanced);
  rex::ui::SetSettingsOverlayCvarLabels(&OverlayCvarLabel);
  rex::ui::SetSettingsOverlayDisplayRows(&DrawOverlayDisplayRows);
  // "Reset all to defaults" also puts back the rows that are not SDK settings: to what
  // a new rally.ini has (normal text).
  rex::ui::SetSettingsOverlayResetHandler([] {
    g_text_steps.store(0);
    rl_frame_rate::Set("game");
    PickInternalResolution(1);
    rl_aspect::Pick("16:9");
  });
}

void SetTextSizeFromIni(const std::string* text) {
  if (text != nullptr) {
    g_file_text_steps = TextSizeFromName(*text);
    g_text_steps.store(*g_file_text_steps);
  }
  if (const char* v = std::getenv("RL_SETTINGS_TEXT_SIZE"); v != nullptr && *v != '\0') {
    g_text_steps.store(TextSizeFromName(v));   // this run only: g_file_text_steps is left as the file has it
  }
}

void PickInternalResolution(int scale) {
  scale = std::clamp(scale, 0, 6);
  g_scale_pick.store(scale);
  rl_plume::SetInternalResolutionScale(scale);
}

bool SetInternalResolutionFromIni(const std::string* text) {
  if (text == nullptr) return true;
  std::string name = *text;
  std::transform(name.begin(), name.end(), name.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  int scale = 0;
  if (name != "window") {
    char* end = nullptr;
    const long n = std::strtol(name.c_str(), &end, 10);
    if (name.empty() || end == nullptr || *end != '\0' || n < 1) return false;
    scale = int(std::min<long>(n, 6));
  }
  g_file_scale = scale;
  g_scale_pick.store(scale);
  rl_plume::SetInternalResolutionScale(scale);
  return true;
}

void SetOverlayFontsReady(bool ready) { g_fonts_ready.store(ready); }

ImFont* PickFontWithSteps(ImFont* const* fonts, const float* sizes, int count, float display_height) {
  const float want = display_height / 42.0f;
  int index = -1;
  for (int i = 0; i < count; ++i) {
    if (fonts[i] != nullptr && (index < 0 || sizes[i] <= want)) index = i;
  }
  if (index < 0) return nullptr;
  // Never past the largest size at which the dialog still fits with every row in reach:
  // a 32nd of the window's height (22 px in a 720-line window, 33 px at 1080).
  const float limit = display_height / 32.0f;
  const auto fits = [&](int i) { return fonts[i] != nullptr && sizes[i] <= limit; };
  const int steps = g_text_steps.load();
  for (int left = steps; left > 0 && index + 1 < count && fits(index + 1); --left) ++index;
  while (index > 0 && !fits(index)) --index;

  // One line whenever the answer changes: a report of small text can be read from the log.
  static std::atomic<int> logged{-1};
  const int key = index | (int(display_height) << 4) | (steps << 20);
  if (logged.exchange(key) != key) {
    REXLOG_WARN("overlay: settings text is {:.0f} px (window height {:.0f}, settings_text_size = {})",
                sizes[index], display_height, kTextSizeNames[steps]);
  }
  return fonts[index];
}

bool SaveScale(const std::filesystem::path& path, std::string* why);

bool SaveWithRows(const std::filesystem::path& path, std::string* why) {
  if (!Save(path, why)) return false;
  if (!SaveScale(path, why)) return false;
  if (!rl_aspect::SaveKey(path, why)) return false;
  // [Display] settings_text_size is not an SDK setting, so Save does not know it. Written
  // when the file already has the key, and added to a file that lacks it only when not
  // "normal" (a new file is not cluttered by a setting nobody touched).
  const int now = g_text_steps.load();
  const bool changed = g_file_text_steps ? *g_file_text_steps != now : now != 0;
  if (!changed) return true;
  if (!SaveKey(path, "Display", "settings_text_size", kTextSizeNames[now])) {
    if (why != nullptr) *why = "settings_text_size could not be written";
    return false;
  }
  g_file_text_steps = now;
  return true;
}

// [Graphics] internal_resolution_scale, by the same rule: written when the file
// has the key, added only when it is not 1.
bool SaveScale(const std::filesystem::path& path, std::string* why) {
  const int now = g_scale_pick.load();
  const bool changed = g_file_scale ? *g_file_scale != now : now != 1;
  if (!changed) return true;
  if (!SaveKey(path, "Graphics", "internal_resolution_scale", ScaleName(now))) {
    if (why != nullptr) *why = "internal_resolution_scale could not be written";
    return false;
  }
  g_file_scale = now;
  return true;
}

}  // namespace rl_settings
