// SEGA Rally Online Arcade -- the SDK's settings screen under the emulated renderer
// (rl_settings_rows.h). Ported from daytona_recomp's src/main.cpp ("The F4 overlay,
// tidied for a player").

#include "rl_settings_rows.h"

#include <rex/cvar.h>
#include <rex/ui/overlay/settings_overlay.h>

#include <imgui.h>

#include <algorithm>
#include <cfloat>
#include <iterator>
#include <string>
#include <string_view>

namespace rl_settings {
namespace {

// Not listed in either view. resolution: the SDK's preset row sets the GAME's video
// mode along with the window, and the game's must stay 1280x720; the Window size row
// below sets the window alone. video_mode_width / _height: that mode itself, whose
// default 0 is not what the game may be told (SetNewFileDefaults); hidden, "Reset all to
// defaults" leaves them alone. plume_vblank_hz: the native renderer's.
// wheel_force_feedback_reverse: retired. wheel_dry_run: ticked by hand with no wheel it
// makes player 1 a wheel nobody is holding. log_test_*: the SDK's switches for testing
// its background log writer. net_lan*: the SDK's play on the home network, which this
// port does not use.
bool OverlayHidesCvar(std::string_view name) {
  return name == "resolution" || name == "video_mode_width" || name == "video_mode_height" ||
         name == "plume_vblank_hz" || name == "wheel_force_feedback_reverse" || name == "wheel_dry_run" ||
         name == "log_test_write_delay_ms" || name == "log_test_error_after_lines" ||
         name.starts_with("net_lan");
}

// Still there with "Show advanced settings" on. The window rows repeat the Display
// section; the rest are plumbing a player has no reason to touch.
bool OverlayCvarIsAdvanced(std::string_view name) {
  static constexpr std::string_view kAdvanced[] = {
      "audio_maxqframes", "audio_pace_callbacks", "ffmpeg_verbose", "input_backend", "guide_button",
      "log_async",
      "mnk_user_index",   "mnk_sensitivity",      "mnk_mouse_capture", "hid_mappings_file",
      "window_width",     "window_height",        "fullscreen",    "overlay_scale",
  };
  return std::find(std::begin(kAdvanced), std::end(kAdvanced), name) != std::end(kAdvanced);
}

// The answer must stay valid after the call: string literals do.
std::string_view OverlayCvarLabel(std::string_view name) {
  if (name == "audio_mute") return "Mute audio";
  if (name == "mnk_mode") return "Keyboard as a controller";
  if (name == "mnk_stick_ramp_ms") return "Steering key ramp (ms)";
  if (name == "stick_dead_zone") return "Stick dead zone (%)";
  if (name == "stick_speed") return "Stick steering speed";
  if (name == "stick_log") return "Stick log";
  if (name == "show_startup_hints") return "Key hints at start";
  if (name == "monitor") return "Monitor";
  return {};
}

void DrawWindowSizeRow() {
  static constexpr const char* kSizes[] = {"1280x720",  "1600x900",  "1920x1080", "2560x1080",
                                           "2560x1440", "3440x1440", "3840x2160"};
  const std::string w = rex::cvar::GetFlagByName("window_width");
  const std::string h = rex::cvar::GetFlagByName("window_height");
  const std::string current = w + "x" + h;
  ImGui::TableNextRow();
  ImGui::TableNextColumn();
  ImGui::AlignTextToFramePadding();
  ImGui::TextUnformatted("Window size");
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("The window's size when the game starts\n[Requires restart to take effect]");
  }
  ImGui::TableNextColumn();
  ImGui::SetNextItemWidth(-FLT_MIN);
  if (!ImGui::BeginCombo("##rl_window_size", current.c_str())) return;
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

}  // namespace

void InstallOverlayRows() {
  rex::ui::SetSettingsOverlayHiddenCvars(&OverlayHidesCvar);
  rex::ui::SetSettingsOverlayAdvancedCvars(&OverlayCvarIsAdvanced);
  rex::ui::SetSettingsOverlayCvarLabels(&OverlayCvarLabel);
  rex::ui::SetSettingsOverlayDisplayRows(&DrawWindowSizeRow);
}

}  // namespace rl_settings
