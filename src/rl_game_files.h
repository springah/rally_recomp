// The game's own files, looked at before the game starts. A data file that is missing or damaged ends or
// crashes the game without a word on the screen, and a default.xex that is damaged can end the start in the
// same way. So the program says which file it is and what to do, and ends. See rl_game_files.cpp.
#pragma once

#include <filesystem>
#include <functional>
#include <optional>
#include <string>

namespace rl_game_files {

// The only default.xex this program runs, by its SHA-1: the recompiled code was made from it, and the table of
// data files belongs to it. Written here and not read from the build's assets/, so that no build comes out without
// the check; CMakeLists.txt compares the two.
inline constexpr char kGameSha1[] = "548128725a5f1e89c32565a1a95ce81bd1b0bce4";

// The program's exit code then. recomplauncher.json has words for it (exit_codes).
inline constexpr int kDamaged = 23;

struct Damage {
    std::string file;    // the first one, from `root` on
    std::string wrong;   // "is missing", "is damaged", ...
    int count = 0;       // how many
};

// Reads every data file in `root`, the folder that holds default.xex (1.3 GB), and logs what it finds. An
// answer only when the game cannot run on them. What is only unusual (a file of another size that is
// not a cut short one) is a line in the log. Told as it goes: 0..1. Throws only what `progress` throws.
// "Nothing wrong" and "could not look" have the same answer. Who has to tell them apart asks for `unread`: the
// first subfolder or file, from `root` on, that the system does not give out, or empty.
std::optional<Damage> Look(const std::filesystem::path& root, const std::function<void(double)>& progress = {},
                           std::filesystem::path* unread = nullptr);

// RL_ANY_GAME_FILES=1 in the environment: the player wants his game files as they are.
bool AnyAllowed();

// The quick look, before a start. default.xex itself has to be the one above, and is read at every start: with
// another one, `file` is "default.xex". Of the data files, names and sizes are looked at every time; one is read
// only when it is not the one that was found whole before, which `seen` (a file of the port's own, in the cache
// folder) keeps by size and date. It reads for three seconds at most, but what seems damaged to its end.
std::optional<Damage> QuickLook(const std::filesystem::path& root, const std::filesystem::path& seen);

// That look, and with damage the message, and the program ends with kDamaged.
void EndIfDamaged(const std::filesystem::path& root, const std::filesystem::path& seen);

}  // namespace rl_game_files
