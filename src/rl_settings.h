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

// RallyApp::OnPostSetup: makes the "vsync" setting if no renderer plugin did, and
// records every setting's value at start so a Save keeps only what changed.
void OnPostSetup();

// RallyApp::OnSaveSettings (the F4 screen's "Save to config"). False = not saved,
// `why` says why. Never empties the file.
bool Save(const std::filesystem::path& path, std::string* why = nullptr);

// One key only (F11 remembered). No-op when the file does not exist.
bool SaveKey(const std::filesystem::path& path, const std::string& section, const std::string& key,
             const std::string& value);

}  // namespace rl_settings
