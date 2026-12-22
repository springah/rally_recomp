// The update check, this port's side. See rl_updates.h.

#include "rl_updates.h"

#include "launcher/launcher_dialog.h"

#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/logging/api.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwctype>
#include <fstream>
#include <future>
#include <system_error>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#define RL_UPDATES_STR2(x) #x
#define RL_UPDATES_STR(x) RL_UPDATES_STR2(x)

namespace rl_updates {
namespace {

std::future<recomp::update::Release> g_check;   // valid while a request is on its way, on the updater's own thread
std::optional<recomp::update::Release> g_answer;
std::string g_clean_up_note;

#ifdef _WIN32
HANDLE g_installing = nullptr;

// One name for each folder the program is in.
std::wstring InstallLockName() {
  std::wstring folder = rex::filesystem::GetExecutableFolder().lexically_normal().wstring();
  uint64_t hash = 14695981039346656037ull;
  for (const wchar_t c : folder) hash = (hash ^ uint64_t(std::towlower(c))) * 1099511628211ull;
  return L"Local\\rally_recomp_update_" + std::to_wstring(hash);
}
#endif

bool AnotherIsInstalling() {
#ifdef _WIN32
  if (HANDLE lock = OpenMutexW(SYNCHRONIZE, FALSE, InstallLockName().c_str())) {
    CloseHandle(lock);
    return true;
  }
#endif
  return false;
}

// The files the updater's list names (as it writes them: <name>.old, one a line).
std::vector<std::string> ListedOldFiles(const std::filesystem::path& folder) {
  std::vector<std::string> names;
  std::ifstream list(folder / "_update_old.txt");
  for (std::string line; std::getline(list, line);) {
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    const bool plain = line.size() > 4 && line.ends_with(".old") && line.find("..") == std::string::npos &&
                       line.find(':') == std::string::npos && line[0] != '/' && line[0] != '\\';
    if (plain) names.push_back(line);
  }
  return names;
}

}  // namespace

recomp::update::Config Config() {
  recomp::update::Config config;
  config.owner = "springah";
  config.repo = "rally_recomp";
  config.product = "rally_recomp";
  config.title = "SEGA Rally Online Arcade";
  config.current_version = RL_UPDATES_STR(RALLY_VERSION);
  config.asset_prefix = "SEGA-Rally-Online-Arcade-PC-";
  config.exe_name = "rally.exe";
  config.keep = {"rally.ini"};
  return config;
}

void CleanUp() {
  const std::filesystem::path folder = rex::filesystem::GetExecutableFolder();
  if (AnotherIsInstalling()) {
    g_clean_up_note = "another window of this program is installing an update; its files are left alone";
    return;
  }
  // The new program starts while the old one is still closing, and the old one
  // has the shader compiler loaded: its two libraries cannot be removed then,
  // and the updater forgets its list after one try. So by name at every start,
  // as the updater itself does for the exe.
  std::vector<std::string> names = ListedOldFiles(folder);
  for (const char* name : {"rally.exe.old", "dxcompiler.dll.old", "dxil.dll.old"}) names.emplace_back(name);
  std::error_code ec;
  // First what an update that was cut off left without a successor: the updater's
  // own clean-up does not look for one.
  for (const std::string& name : names) {
    const std::filesystem::path aside = folder / name;
    const std::filesystem::path target = folder / name.substr(0, name.size() - 4);
    if (!std::filesystem::exists(aside, ec) || std::filesystem::exists(target, ec) || ec) continue;
    std::filesystem::rename(aside, target, ec);
    g_clean_up_note += (g_clean_up_note.empty() ? "an update was cut off: " : ", ") + name +
                       (ec ? " could not be put back" : " put back");
    if (ec) return;   // and so nothing is taken away either
  }
  recomp::update::CleanUp(Config(), folder);
  for (const std::string& name : names) {
    if (std::filesystem::exists(folder / name.substr(0, name.size() - 4), ec)) {
      std::filesystem::remove(folder / name, ec);
    }
  }
}

const std::string& CleanUpNote() { return g_clean_up_note; }

bool BeginInstall() {
#ifdef _WIN32
  if (g_installing != nullptr) return true;
  HANDLE lock = CreateMutexW(nullptr, FALSE, InstallLockName().c_str());
  if (lock != nullptr && GetLastError() == ERROR_ALREADY_EXISTS) {
    CloseHandle(lock);
    return false;
  }
  g_installing = lock;   // gone with this program in any case
#endif
  return true;
}

void EndInstall() {
#ifdef _WIN32
  if (g_installing != nullptr) CloseHandle(g_installing);
  g_installing = nullptr;
#endif
}

void RunMessageBoxes() {
  if (BeginInstall()) {
    recomp::update::RunPrompt(Config(), rex::filesystem::GetExecutableFolder());
  } else {
    REXLOG_WARN("update: another window of this program has an update open; this one ends");
#ifdef _WIN32
    MessageBoxW(nullptr,
                L"Another window of this program is installing an update, or has its messages about one still open.\n\n"
                L"Finish that one first, then try again.",
                L"SEGA Rally Online Arcade - update", MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
#endif
  }
  rex::FlushLogging();
  std::fflush(stdout);
  std::fflush(stderr);
  std::_Exit(0);
}

void Ask() {
  if (g_check.valid()) return;
  g_answer.reset();
  REXLOG_WARN("update: asking GitHub for the newest release");
  g_check = recomp::update::Check(Config());
}

bool Asking() { return g_check.valid(); }

const std::optional<recomp::update::Release>& Poll() {
  if (g_check.valid() && g_check.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
    g_answer = g_check.get();
    REXLOG_WARN("update: {}", g_answer->message);
  }
  return g_answer;
}

bool QuitAndUpdate() { return rally::launcher::RestartOnUpdatePage(); }

void RunTest(const std::function<void()>& quit) {
  static const double at = [] {
    const char* v = std::getenv("RL_TEST_UPDATE_CHECK");
    return v != nullptr ? std::atof(v) : 0.0;
  }();
  if (at <= 0.0) return;
  static const auto first = std::chrono::steady_clock::now();
  static int step = 0;   // 0 waiting, 1 asked, 2 answered
  if (step == 0 && std::chrono::duration<double>(std::chrono::steady_clock::now() - first).count() >= at) {
    step = 1;
    Ask();
  } else if (step == 1 && Poll()) {
    step = 2;
    const recomp::update::Release& r = *Poll();
    REXLOG_WARN("update: RL_TEST_UPDATE_CHECK: {}, tag '{}', page '{}', bundle '{}', checksum '{}'",
                r.status == recomp::update::Release::Status::kNewer      ? "newer"
                : r.status == recomp::update::Release::Status::kUpToDate ? "up to date"
                                                                         : "no answer",
                r.tag, r.page_url, r.zip_url, r.sha_url);
    if (r.status == recomp::update::Release::Status::kNewer && std::getenv("RL_TEST_UPDATE_RESTART") != nullptr &&
        QuitAndUpdate()) {
      quit();
    }
  }
}

}  // namespace rl_updates
