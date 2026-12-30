// The SDK's own settings screen (its F4 dialog), which only the emulated renderer
// (--gpu_plugin=xenos, the reference for test runs) still shows: which of the
// SDK's settings it hides or tucks behind "Show advanced settings", plain
// labels, and a Window size row. Built with that renderer only (RALLY_EMULATED_GPU).
// The game's settings menu is rl_menu.h.
#pragma once

namespace rl_settings {

// RallyApp::OnPostSetup, after rl_settings::OnPostSetup().
void InstallOverlayRows();

}  // namespace rl_settings
