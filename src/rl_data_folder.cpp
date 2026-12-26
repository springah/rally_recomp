// The folder everything the game writes goes to. See rl_data_folder.h.

#include "rl_data_folder.h"

#include "update/self_update.h"   // BoxesOff

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/logging/sink.h>
#include <rex/platform/env.h>
#include <rex/system.h>

#include <spdlog/pattern_formatter.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <system_error>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif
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
constexpr const char* kProbe = "rally-write-test-";
constexpr const char* kTitleId = "58410AC2";

constexpr const char* kVariableName = "RECOMPLAUNCHER_DATA";

std::string g_old_saves, g_old_saves_place;

void WaitAMoment() { std::this_thread::sleep_for(std::chrono::milliseconds(250)); }

unsigned long ProcessNumber() {
#ifdef _WIN32
  return GetCurrentProcessId();
#else
  return static_cast<unsigned long>(getpid());
#endif
}

// Writes a byte into a file that was not there, and takes it away again.
bool WriteNew(const fs::path& file) {
#ifdef _WIN32
  std::FILE* const out = _wfopen(file.c_str(), L"wbx");
#else
  std::FILE* const out = std::fopen(file.c_str(), "wbx");
#endif
  if (out == nullptr) return false;
  bool ok = std::fputc('x', out) != EOF;
  ok = std::fclose(out) == 0 && ok;
  std::error_code ec;
  if (!fs::remove(file, ec)) {   // a virus scanner may be looking at it
    WaitAMoment();
    fs::remove(file, ec);
  }
  return ok;
}

// Makes the folder when it is not there, and tries it with a file of this process's own: twice, with
// another name and a moment between, so that something that only got in the way does not count.
bool CanWrite(const fs::path& folder) {
  for (int attempt = 1; attempt <= 2; ++attempt) {
    if (attempt > 1) WaitAMoment();
    std::error_code ec;
    fs::create_directories(folder, ec);
    if (!fs::is_directory(folder, ec)) continue;
    if (WriteNew(folder / (kProbe + std::to_string(ProcessNumber()) + "-" + std::to_string(attempt) + ".tmp"))) return true;
  }
  return false;
}

// The same for the file --log_file names, which is only opened for adding, and taken away when it was not there.
bool CanAddTo(const fs::path& file) {
  std::error_code ec;
  if (file.has_parent_path()) fs::create_directories(file.parent_path(), ec);
  const bool was_there = fs::exists(file, ec) || ec;   // (cannot be told: take it as there)
  for (int attempt = 1; attempt <= 2; ++attempt) {
    if (attempt > 1) WaitAMoment();
    std::ofstream out(file, std::ios::binary | std::ios::app);
    if (!out.is_open()) continue;
    out.close();
    if (!was_there) fs::remove(file, ec);
    return true;
  }
  return false;
}

struct Hidden {
  std::string folder;   // without the last slash
  std::string shown;
};

// The profile folder in the spellings a path may have it in, and last the Documents folder, which then only
// counts where it was moved out of the profile ("D:\OneDrive - Ann Smith\Documents").
std::vector<Hidden> HiddenFolders() {
  std::vector<Hidden> names;
  const auto add = [&names](std::string name, const char* shown) {
    while (!name.empty() && (name.back() == '\\' || name.back() == '/')) name.pop_back();
    if (name.size() > 3) names.push_back({std::move(name), shown});
  };
#ifdef _WIN32
  const std::string home = rex::platform::env::get("USERPROFILE").value_or("");
  add(home, "%USERPROFILE%");
  if (!home.empty()) {   // and as the short form (C:\Users\ABCDEF~1), which temporary folders are often named by
    std::wstring small(MAX_PATH, L'\0');
    const DWORD n = GetShortPathNameW(rex::to_path(home).c_str(), small.data(), DWORD(small.size()));
    if (n > 0 && n < small.size()) add(rex::path_to_utf8(fs::path(small.substr(0, n))), "%USERPROFILE%");
  }
  add(rex::path_to_utf8(rex::filesystem::GetUserFolder()), "Documents");
#else
  add(rex::platform::env::get("HOME").value_or(""), "~");
#endif
  return names;
}

bool SameLetter(char a, char b) {
#ifdef _WIN32
  const auto plain = [](char c) { return c == '/' ? '\\' : c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c; };
  return plain(a) == plain(b);
#else
  return a == b;
#endif
}

// Could this letter be more of the folder's name ("C:\Users\ann" in "C:\Users\anna")?
bool GoesOn(char c) {
  const auto u = static_cast<unsigned char>(c);
  return u >= 0x80 || std::isalnum(u) != 0 || c == '_' || c == '-';
}

// The log's own form of a line, without the profile folder's name.
class Formatter final : public spdlog::formatter {
 public:
  explicit Formatter(std::unique_ptr<spdlog::formatter> inner) : inner_(std::move(inner)) {}

  void format(const spdlog::details::log_msg& msg, spdlog::memory_buf_t& dest) override {
    spdlog::memory_buf_t line;
    inner_->format(msg, line);
    const std::string shown = WithoutProfile(std::string(line.data(), line.size()));
    dest.append(shown.data(), shown.data() + shown.size());
  }
  std::unique_ptr<spdlog::formatter> clone() const override { return std::make_unique<Formatter>(inner_->clone()); }

 private:
  std::unique_ptr<spdlog::formatter> inner_;
};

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
        "\n\nThe game did not start.\n\nThat file was named with --log_file: name another "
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
                     " there, so it did not start.\n\n";
  switch (folder.from) {
    case From::kDefault:
      text += std::string("Move the folder ") + kExe +
              " is in to a place you can write to, such as your Documents or a games folder, not Program Files. Then "
              "start the game again.";
      break;
    case From::kArgument:
      text += "The folder was named with --data_root. Is it read-only, full, or on a drive that is not connected? Put that "
              "right, or name another folder.";
      break;
    case From::kVariable:
      text += std::string("The folder was named by RecompLauncher (the variable ") + kVariableName +
              "). Is it read-only, full, or on a drive that is not connected? Put that right, or move the game in the "
              "launcher. If you do not use the launcher, remove that variable.";
      break;
  }
  End(text);
}

std::string WithoutProfile(std::string text) {
  static const std::vector<Hidden> hidden = HiddenFolders();
  for (const auto& [folder, shown] : hidden) {
    for (auto at = text.begin();;) {
      at = std::search(at, text.end(), folder.begin(), folder.end(), SameLetter);
      if (at == text.end()) break;
      const auto start = at - text.begin();
      const size_t after = size_t(start) + folder.size();
      if (after < text.size() && GoesOn(text[after])) {
        ++at;
        continue;
      }
      text.replace(size_t(start), folder.size(), shown);
      at = text.begin() + start + std::ptrdiff_t(shown.size());
    }
  }
  return text;
}

void HideProfileInLog() {
  const std::shared_ptr<spdlog::logger> logger = rex::GetLogger();
  if (logger == nullptr) return;
  // The sinks are the same for every category of the log.
  for (const spdlog::sink_ptr& sink : logger->sinks()) {
    // (That one is the SDK's console on the screen, with a form of its own.)
    if (dynamic_cast<rex::LogCaptureSink*>(sink.get()) != nullptr) continue;
    sink->set_formatter(
        std::make_unique<Formatter>(std::make_unique<spdlog::pattern_formatter>(rex::LogConfig{}.file_pattern)));
  }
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
