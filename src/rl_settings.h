// rally.ini, the player's settings file: the same sections and key names as
// daytona_recomp's daytona.ini for every setting this port has. See
// rl_settings.cpp.
#pragma once

#include <filesystem>
#include <string>

namespace rex {
struct PathConfig;
}

namespace rl_settings {

// RallyApp::OnConfigurePaths: make the file if there is none, give the SDK's
// settings the defaults a new file has, then apply the file. `base_dir` is the
// folder rally.ini is in (the exe folder). `config_path` receives the path
// (also what the SDK reads as flat lines: ReXApp's config_path).
void ConfigurePaths(const std::filesystem::path& base_dir, rex::PathConfig& paths);

// The folder [Storage] game_path names, made absolute (relative to base_dir);
// empty when the key is empty. Read by ConfigurePaths. Whether it is still
// there is the caller's question: the set-up window says so when it is gone.
std::filesystem::path IniGamePath();

// A new rally.ini at `path`, as the first start writes one; nothing when a file
// is there already. For `rally --prepare`, which writes no other settings.
void WriteNewFile(const std::filesystem::path& path);

// RallyApp::OnPreSetup, once the log is open: says in the log what the file said
// that was not understood.
void LogWarnings();
// How many of those there were (the start-up line says so too).
int WarningCount();

// RallyApp::OnConfigurePaths, before the log is open: this run's rally_NNN.log goes
// into `folder` (--data_root's logs), not beside the executable. Not with an
// explicit --log_file: the player chose that place.
void KeepLogsIn(const std::filesystem::path& folder);

// RallyApp::OnPreSetup, once the log is open: cuts the logs folder back
// to the newest 20 rally_NNN.log files, this run's included.
// Not with an explicit --log_file: the player chose that place.
// RL_KEEP_LOGS=<n> keeps another number, 0 keeps them all.
void RemoveOldLogs();
// The log this run writes, once it is open; empty when it cannot be told.
std::filesystem::path ThisRunsLog();

// The settings of the native renderer that are neither the SDK's nor kept by a
// part of their own (rl_aspect, rl_hud, rl_frame_rate): what is in force. Filled
// from the file at start; afterwards the settings menu's, on the game's thread.
struct Picked {
  int scale = 1;                      // [Graphics] internal_resolution_scale, 1 to 6; 0 = the window's size
  std::string antialiasing = "off";   // [Graphics] antialiasing: off, 2, 4 or 8
  std::string anisotropic = "app";    // [Graphics] anisotropic_filtering, read when the game starts
  bool gamma_ramp = true;             // [Graphics] gamma_ramp
  std::string text_size = "normal";   // [Display] settings_text_size: tiny, small, normal, large
  std::string wheel_checked = "false";   // [Wheel] force_feedback_checked (rl_wheel.h, SetChecked)
  bool check_at_start = true;         // [Updates] check_at_start, read when the game starts (rl_updates.h)
  std::string skip_version;           // [Updates] skip_version: the release nobody asks about ("v0.1.8"), or empty
};
Picked& InForce();
// Hands it to the renderer as well, which takes it up at the next frame.
void PickInternalResolution(int scale);
// [Graphics] aspect_ratio as a new file has it: 16:9, or auto on a Steam Deck, whose
// screen is 16:10.
const char* NewFileAspect();
// RallyApp::OnPreSetup under --gpu_plugin=xenos: the emulated renderer's own settings
// for internal_resolution_scale and anisotropic_filtering. One named on the command
// line stays. (Only in a build with that renderer, RALLY_EMULATED_GPU.)
void TellEmulatedRenderer();

// RallyApp::OnPostSetup: makes the "vsync" setting if no renderer plugin did, and
// records every setting's value at start so a Save keeps only what changed.
void OnPostSetup();

// RallyApp::OnSaveSettings: "Save to config" of the SDK's own settings screen,
// which only the emulated renderer shows. False = not saved, `why` says why.
// Never empties the file.
bool Save(const std::filesystem::path& path, std::string* why = nullptr);

// One key only (F11 remembered, the set-up window's game_path and skip_version); every other line
// stays as it is. False when there is no file or it could not be written; `why` says which.
bool SaveKey(const std::filesystem::path& path, const std::string& section, const std::string& key,
             const std::string& value, std::string* why = nullptr);

// The switch "Check at every start" of the library's updates page (UpdatesHost): what it
// says now, and the player's choice, put in force and written to [Updates] check_at_start
// in `path` at once. The next start reads it. False when it could not be written, with the
// reason for the player in `why`. One thread, the menu's.
bool CheckAtStart();
bool SetCheckAtStart(const std::filesystem::path& path, bool on, std::string* why);

// Puts this text in the file in one step; false with the reason in `why`, the old
// file untouched. Where that step is refused (a scanner holds the file) it is
// written into the file instead; should that fail as well the complete text stays
// beside it as <name>.saved, which no save touches again; `why` and the log name
// it, and so does every later start.
bool ReplaceTextFile(const std::filesystem::path& path, const std::string& text, std::string* why);
// The comment line above the settings that stand before the first [Section].
const char* FlatMarker();

}  // namespace rl_settings
