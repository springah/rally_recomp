// The one folder everything the game writes goes to, when there is one: rally.ini,
// cache/, logs/, the saves (saves/) and the game (game/). Without one, all of that is
// beside rally.exe and the saves are in Documents\rally.
//
// Written to be carried over to the sibling ports: the names of this port are at the
// top of the .cpp.
#pragma once

#include <filesystem>
#include <string>

namespace rl_data_folder {

enum class From {
  kDefault,    // none was named
  kArgument,   // --data_root=<folder>
  kVariable,   // RECOMPLAUNCHER_DATA, the same folder as RecompLauncher names it for every game it
               // starts: with its "Skip Easy Setup" it passes no arguments at all
};

struct Folder {
  std::filesystem::path root;   // empty: none (kDefault)
  From from = From::kDefault;
};

// Decided at the first call, from the command line and then the variable.
const Folder& InUse();

// The program's exit code when it could not write where it has to.
// recomplauncher.json has words for it (exit_codes).
inline constexpr int kCannotWrite = 20;

// Before the log is opened, which would otherwise end the program without a word: can
// the folder and its logs be written to (without a folder, the logs beside the
// executable; with --log_file, that file)? If not, says which, where it came from and
// what to do, in a message box, or on stderr alone in a run nobody watches
// (RECOMP_NO_BOXES), and ends the program with kCannotWrite. Leaves no file behind.
void EndIfNotWritable(const std::filesystem::path& exe_dir);

// The text with the player's profile folder as %USERPROFILE% (~ on Linux), wherever it stands in
// it. Its name is his account's, for many people their real one, and players attach the log to
// public reports. A Documents folder outside the profile is written as Documents, for the same
// reason. Any other folder stays as it is.
std::string WithoutProfile(std::string text);

// Every line of the log from here on is written that way, whoever logs it: this port, the menu
// library, the SDK. Once, right after the log is opened (RallyApp::OnPostInitLogging).
void HideProfileInLog();

// For the log, at every start: the folder in use and why, and where the saves are.
std::string LogLine(const std::filesystem::path& saves);

// Are there saves in the place without a folder (`usual`) and none yet in `saves`? Nothing is moved
// or copied: OldSaves then has a sentence for the player, and OldSavesPlace the place, both with
// the full paths. Both are empty otherwise.
void LookForOldSaves(const std::filesystem::path& usual, const std::filesystem::path& saves);
const std::string& OldSaves();
const std::string& OldSavesPlace();

}  // namespace rl_data_folder
