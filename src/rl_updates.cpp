// The update check, this port's side. See rl_updates.h.

#include "rl_updates.h"

#include "rl_wheel.h"

#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/process_exit.h>
#include <rex/logging/api.h>
#include <rex/platform/env.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <utility>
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
std::vector<std::string> g_notes;   // what FinishUpdate had to say before there was a log file

[[noreturn]] void End(int code) {
  rl_wheel::StopForces();   // (none can be on today: this ends before a game runs)
  rex::FlushAndEndProcess(code);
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

bool ByLauncher() {
  static const bool by = rex::platform::env::get("RECOMPLAUNCHER").value_or("") == "1";
  return by;
}

void FinishUpdate(bool command) {
#ifdef _WIN32
  namespace update = recomp::update;
  const std::filesystem::path folder = rex::filesystem::GetExecutableFolder();
  const update::Recovery found = update::FinishInterrupted(Config(), folder);
  if (!found.log.empty()) g_notes.push_back(found.log);
  if (found.next == update::Recovery::Next::kGoOn) {
    if (std::string left = update::CleanUp(Config(), folder); !left.empty()) g_notes.push_back(std::move(left));
    return;
  }
  // A command without a window is waited for by whoever gave it: no message box,
  // and no second program.
  std::string tell = found.player;
  int code = 1;
  if (found.next == update::Recovery::Next::kRestart) {
    tell = "The game was updated while it started. Start it again.";
    // When that fails, the updater's own words: the old version may be back, or
    // rally.exe be gone.
    if (!command && update::Relaunch(Config(), folder, {}, &tell)) {
      code = 0;
      tell.clear();
    }
  }
  std::fprintf(stderr, "update: %s\n", found.log.c_str());
  if (!tell.empty()) {
    std::fprintf(stderr, "update: for the player: %s\n", tell.c_str());
    if (!command && update::BoxesOff()) {   // a run nobody watches
      std::fprintf(stderr, "message box (not shown): %s\n", tell.c_str());
    } else if (!command) {
      MessageBoxW(nullptr, rex::to_path(tell).wstring().c_str(), L"SEGA Rally Online Arcade - update",
                  MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
    }
  }
  End(code);
#else
  (void)command;
#endif
}

void LogNotes() {
  for (const std::string& note : g_notes) REXLOG_WARN("update: {}", note);
  g_notes.clear();
}

void RunMessageBoxes() {
  recomp::update::RunPrompt(Config(), rex::filesystem::GetExecutableFolder(), SetupArguments());
  End(0);
}

void Ask() {
  if (g_check.valid() || ByLauncher()) return;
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

const std::vector<std::string>& SetupArguments() {
  static const std::vector<std::string> names = {"--update", "--rally_setup", "--rally_setup_source=",
                                                 "--rally_setup_no_copy"};
  return names;
}

void ForgetTestScripts() {
#ifdef _WIN32
  for (const wchar_t* name : {L"RL_AUTOPILOT_SCRIPT", L"MNK_KEY_SCRIPT", L"REX_PAD_SCRIPT", L"RL_MENU_SCRIPT",
                              L"RL_KEY_TEST", L"RL_TEST_UPDATE_CHECK", L"RL_TEST_UPDATE_RESTART", L"RL_UPDATE_AUTO"}) {
    SetEnvironmentVariableW(name, nullptr);
  }
#endif
}

bool QuitAndUpdate() {
#ifdef _WIN32
  ForgetTestScripts();
  SetEnvironmentVariableW(L"RL_QUIT_AFTER", nullptr);
  // --data_root and the like stay as they were; what was said about the set-up window was for this start.
  const bool started = recomp::update::Relaunch(Config(), rex::filesystem::GetExecutableFolder(), SetupArguments(), nullptr,
                                                {"--update"});
  REXLOG_WARN("update: {}", started ? "started the program again with --update"
                                    : "could not start the program again with --update");
  return started;
#else
  return false;
#endif
}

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
