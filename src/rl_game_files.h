// The game this program is made for.
#pragma once

namespace rl_game_files {

// The only default.xex this program runs, by its SHA-1: the recompiled code was made from it.
// Written here and not read from the build's assets/, so that no build comes out without the check; CMakeLists.txt
// compares the two.
inline constexpr char kGameSha1[] = "548128725a5f1e89c32565a1a95ce81bd1b0bce4";

}  // namespace rl_game_files
