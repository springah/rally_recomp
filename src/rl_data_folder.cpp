// The folder everything the game writes goes to. See rl_data_folder.h.

#include "rl_data_folder.h"

#include "update/self_update.h"   // BoxesOff

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/logging/api.h>
#include <rex/platform/env.h>
#include <rex/system.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <system_error>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace rl_data_folder {
namespace {

namespace fs = std::filesystem;

// This port's own.
constexpr const char* kGame = "SEGA Rally Online Arcade";
constexpr const char* kExe = "rally.exe";
constexpr const char* kProbe = "rally-write-test.tmp";
constexpr const char* kTitleId = "58410AC2";

constexpr const char* kVariableName = "RECOMPLAUNCHER_DATA";

std::string g_old_saves, g_old_saves_place;

// Makes the folder when it is not there, writes a byte into a new file and takes the file away again.
bool CanWrite(const fs::path& folder) {
  std::error_code ec;
  fs::create_directories(folder, ec);
  if (!fs::is_directory(folder, ec)) return false;
  const fs::path probe = folder / kProbe;
  bool ok = false;
  {
    std::ofstream out(probe, std::ios::binary | std::ios::trunc);
    out.put('x');
    out.close();
    ok = !out.fail();
  }
  fs::remove(probe, ec);
  return ok;
}

// The same for the file --log_file names, which is only added to and taken away when it was not there.
bool CanAddTo(const fs::path& file) {
  std::error_code ec;
  if (file.has_parent_path()) fs::create_directories(file.parent_path(), ec);
  const bool was_there = fs::exists(file, ec);
  bool ok = false;
  {
    std::ofstream out(file, std::ios::binary | std::ios::app);
    ok = out.is_open();
  }
  if (ok && !was_there) fs::remove(file, ec);
  return ok;
}

[[noreturn]] void End(const std::string& text) {
  std::string flat = text;
  std::replace(flat.begin(), flat.end(), '\n', ' ');
  std::fprintf(stderr, "error: %s\n", flat.c_str());
  std::fflush(stderr);
  if (!recomp::update::BoxesOff()) {
#ifdef _WIN32
    MessageBoxW(nullptr, rex::to_path(text).wstring().c_str(), rex::to_path(kGame).wstring().c_str(),
                MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
#else
    rex::ShowSimpleMessageBox(rex::SimpleMessageBoxType::Error, text);
#endif
  }
  rex::FlushLogging();
  std::fflush(stdout);
  std::fflush(stderr);
  std::_Exit(kCannotWrite);
}

// Does the console's save area under `folder` hold a saved game: <player>/<title>/00000001/<anything>?
bool HoldsSaves(const fs::path& folder) {
  std::error_code ec;
  for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code inner;
    if (fs::directory_iterator(it->path() / kTitleId / "00000001", inner) != fs::directory_iterator() && !inner) {
      return true;
    }
  }
  return false;
}

}  // namespace

const Folder& InUse() {
  static const Folder folder = [] {
    if (fs::path given = rex::to_path(rex::cvar::GetFlagByName("data_root")); !given.empty()) {
      return Folder{std::move(given), From::kArgument};
    }
    if (fs::path named = rex::to_path(rex::platform::env::get(kVariableName).value_or("")); !named.empty()) {
      return Folder{std::move(named), From::kVariable};
    }
    return Folder{};
  }();
  return folder;
}

void EndIfNotWritable(const fs::path& exe_dir) {
  const Folder& folder = InUse();
  const std::string log_file = rex::cvar::GetFlagByName("log_file");
  if (!log_file.empty() && !CanAddTo(rex::to_path(log_file))) {
    End(std::string(kGame) + " cannot write its log:\n" + log_file +
        "\n\nThe game did not start, and nothing was changed.\n\nThat file was named with --log_file: name another "
        "one, or leave it out.");
  }
  // (Without a folder only the logs are asked for: the rest beside the executable may be read-only, as before.)
  fs::path refused;
  if (!folder.root.empty() && !CanWrite(folder.root)) refused = folder.root;
  else if (log_file.empty() && !CanWrite((folder.root.empty() ? exe_dir : folder.root) / "logs")) {
    refused = (folder.root.empty() ? exe_dir : folder.root) / "logs";
  }
  if (refused.empty()) return;
  refused.make_preferred();
  std::string text = std::string(kGame) + " cannot write to this folder:\n" + rex::path_to_utf8(refused) +
                     "\n\nThe game keeps its " + (folder.root.empty() ? "logs" : "settings, saves and logs") +
                     " there, so it did not start. Nothing was changed.\n\n";
  switch (folder.from) {
    case From::kDefault:
      text += std::string("Move the folder ") + kExe +
              " is in to a place you can write to, such as your Documents or a games folder, not Program Files. Then "
              "start the game again.";
      break;
    case From::kArgument:
      text += "The folder was named with --data_root. Is it read-only, or on a drive that is not connected? Put that "
              "right, or name another folder.";
      break;
    case From::kVariable:
      text += std::string("The folder was named by RecompLauncher (the variable ") + kVariableName +
              "). Is it read-only, or on a drive that is not connected? Put that right, or move the game in the "
              "launcher. If you do not use the launcher, remove that variable.";
      break;
  }
  End(text);
}

std::string LogLine(const fs::path& saves) {
  const Folder& folder = InUse();
  std::string line = "data folder: ";
  switch (folder.from) {
    case From::kDefault: line += std::string("beside ") + kExe + " (the default: none was named)"; break;
    case From::kArgument: line += rex::path_to_utf8(folder.root) + " (from --data_root)"; break;
    case From::kVariable:
      line += rex::path_to_utf8(folder.root) + " (from the variable " + kVariableName + ", which RecompLauncher sets)";
      break;
  }
  return line + "; saves in " + rex::path_to_utf8(saves);
}

void LookForOldSaves(const fs::path& usual, const fs::path& saves) {
  g_old_saves.clear();
  g_old_saves_place.clear();
  if (InUse().from == From::kDefault || usual.empty() || !HoldsSaves(usual) || HoldsSaves(saves)) return;
  fs::path from = usual, to = saves;
  g_old_saves_place = rex::path_to_utf8(from.make_preferred());
  g_old_saves = "Your earlier saves are still in " + g_old_saves_place + ", and this start uses " +
                rex::path_to_utf8(to.make_preferred()) +
                ": to go on with them, quit, copy what is in the first folder into the second, and start again.";
}

const std::string& OldSaves() { return g_old_saves; }
const std::string& OldSavesPlace() { return g_old_saves_place; }

}  // namespace rl_data_folder
