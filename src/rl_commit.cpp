// SEGA Rally Online Arcade -- the commit this program was built from (rl_commit.h).
// The only file that is compiled again when just the commit has changed.

#include "rl_commit.h"

#include "rally_commit_id.h"   // written by the build: scripts/write_commit.cmake

namespace {
// scripts/stage_release.ps1 looks for this text in the program.
constexpr char kStamp[] = "rally built from commit " RALLY_COMMIT ".";
}  // namespace

const char* RallyCommitStamp() { return kStamp; }
