// The curated F4 settings screen for rally_recomp, the same
// as daytona_recomp's for the settings the two ports share: which SDK settings
// are hidden or tucked behind "Show advanced settings", plain labels, a Window
// size row and a Settings text size row, and the text size's key in rally.ini
// ([Display] settings_text_size). See rl_settings_rows.cpp.
#pragma once

#include <filesystem>
#include <string>
#include <string_view>

struct ImFont;

namespace rl_settings {

// RallyApp::OnPostSetup, after rl_settings::OnPostSetup(): hands the SDK's
// settings screen the hidden / advanced / label lists, the Display rows and the
// reset hook.
void InstallOverlayRows();

// rl_settings.cpp LoadIni, once, after the [Display] keys: the text of
// [Display] settings_text_size, or nullptr when the file has no such key.
// (RL_SETTINGS_TEXT_SIZE=normal|large|larger overrides it for one run, for tests.)
void SetTextSizeFromIni(const std::string* text);

// RallyApp::OnPostSetup, once the overlay's fonts are made: says whether the
// app's own font ladder is what the settings screen draws with. Without it (the
// emulated renderer's own dialog) the Settings text size row is not drawn,
// because nothing would change.
void SetOverlayFontsReady(bool ready);

// [Graphics] internal_resolution_scale from rally.ini (nullptr: the key is not
// there): a number from 1, or "window". False when the text is neither.
bool SetInternalResolutionFromIni(const std::string* text);

// What the Internal resolution row does: 1 to 6, or 0 for the window's.
void PickInternalResolution(int scale);

// The overlay font for the settings screen: the ladder font for the window's
// height (the rule PickOverlayFont in main.cpp already has), then the player's
// "Settings text size" steps up from there, never past the largest size at which
// the screen still fits. `fonts` / `sizes` are kOverlayFontSizes' fonts and
// pixel sizes. nullptr when no font exists yet.
ImFont* PickFontWithSteps(ImFont* const* fonts, const float* sizes, int count, float display_height);

// RallyApp::OnSaveSettings, the F4 save handler, and the RL_TEST_SAVE_SETTINGS
// path: Save() as it is, then the text size's key. False = not saved, `why` says
// why.
bool SaveWithRows(const std::filesystem::path& path, std::string* why = nullptr);

}  // namespace rl_settings
