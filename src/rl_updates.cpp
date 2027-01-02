// The update check, this port's side. See rl_updates.h.

#include "rl_updates.h"

#include "rl_wheel.h"

#include <ports_menu/setup_pages.h>
#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/process_exit.h>
#include <rex/logging/api.h>
#include <rex/platform/env.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <memory>
#include <mutex>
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

std::future<pmenu::update::Release> g_check;   // valid while a request is on its way, on the updater's own thread
std::optional<pmenu::update::Release> g_answer;
std::vector<std::string> g_notes;   // what FinishUpdate had to say before there was a log file

[[noreturn]] void End(int code) {
  rl_wheel::StopForces();   // (none can be on today: this ends before a game runs)
  rex::FlushAndEndProcess(code);
}

// For a program that is started anew for an update (update::Relaunch, `without`): the arguments that told the set-up
// window what to do, which were for this run.
const std::vector<std::string>& SetupArguments() {
  static const std::vector<std::string> names = {"--update", "--rally_setup", "--rally_setup_source=",
                                                 "--rally_setup_no_copy"};
  return names;
}

// Test switches belong to the run they were set for too: scripted presses must not reach the Updates page, or the
// updated program.
void ForgetTestScripts() {
#ifdef _WIN32
  for (const wchar_t* name : {L"RL_AUTOPILOT_SCRIPT", L"MNK_KEY_SCRIPT", L"REX_PAD_SCRIPT", L"RL_MENU_SCRIPT",
                              L"RL_KEY_TEST", L"RL_TEST_UPDATE_CHECK", L"RL_TEST_UPDATE_RESTART", L"RL_UPDATE_AUTO"}) {
    SetEnvironmentVariableW(name, nullptr);
  }
#endif
}

}  // namespace

pmenu::update::Config Config() {
  pmenu::update::Config config;
  config.owner = "springah";
  config.repo = "rally_recomp";
  config.product = "rally_recomp";
  config.title = "SEGA Rally Online Arcade";
  config.current_version = RL_UPDATES_STR(RALLY_VERSION);
  config.asset_prefix = "SEGA-Rally-Online-Arcade-PC-";
  config.exe_name = "rally.exe";
  config.keep = {"rally.ini"};
  config.keep_previous = true;
  return config;
}

bool ByLauncher() {
  static const bool by = rex::platform::env::get("RECOMPLAUNCHER").value_or("") == "1";
  return by;
}

void FinishUpdate(bool command) {
#ifdef _WIN32
  namespace update = pmenu::update;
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
  pmenu::update::RunPrompt(Config(), rex::filesystem::GetExecutableFolder(), SetupArguments());
  End(0);
}

void Ask() {
  if (g_check.valid() || ByLauncher()) return;
  g_answer.reset();
  REXLOG_WARN("update: asking GitHub for the newest release");
  g_check = pmenu::update::Check(Config());
}

bool Asking() { return g_check.valid(); }

const std::optional<pmenu::update::Release>& Poll() {
  if (g_check.valid() && g_check.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
    g_answer = g_check.get();
    REXLOG_WARN("update: {}", g_answer->message);
  }
  return g_answer;
}

bool QuitAndUpdate() {
#ifdef _WIN32
  ForgetTestScripts();
  SetEnvironmentVariableW(L"RL_QUIT_AFTER", nullptr);
  // --data_root and the like stay as they were; what was said about the set-up window was for this start.
  const bool started = pmenu::update::Relaunch(Config(), rex::filesystem::GetExecutableFolder(), SetupArguments(), nullptr,
                                                {"--update"});
  REXLOG_WARN("update: {}", started ? "started the program again with --update"
                                    : "could not start the program again with --update");
  return started;
#else
  return false;
#endif
}

pmenu::SetupUpdates ForSetupWindow() {
  namespace update = pmenu::update;
  struct State {
    std::future<update::Release> check;
    update::Release release;
    std::future<update::InstallResult> install;
    std::shared_ptr<update::Progress> progress;
  };
  const auto state = std::make_shared<State>();
  const std::filesystem::path folder = rex::filesystem::GetExecutableFolder();
  pmenu::SetupUpdates updates;
  if (ByLauncher()) updates.off = kByLauncher;
#ifndef _WIN32
  updates.installs = false;
#endif
  // Before the game runs, the only network request this program makes, and only from here.
  updates.check = [state] { state->check = update::Check(Config()); };
  updates.checked = [state](pmenu::SetupRelease& answer) {
    if (state->check.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
    state->release = state->check.get();
    const update::Release& r = state->release;
    using From = update::Release::Status;
    using To = pmenu::SetupRelease::State;
    answer.state = r.status == From::kNewer ? To::Newer : r.status == From::kUpToDate ? To::UpToDate : To::Failed;
    answer.message = r.message;
    answer.tag = r.tag;
    answer.page_url = r.page_url;
    answer.installable = !r.zip_url.empty() && !r.sha_url.empty();
    return true;
  };
  updates.install = [state, folder](const pmenu::SetupRelease&) {   // (the one that `checked` gave)
    state->progress = std::make_shared<update::Progress>();
    state->install = update::DownloadAndInstall(Config(), state->release, folder, state->progress);
  };
  updates.step = [state] {
    pmenu::SetupUpdateStep step;
    if (state->progress == nullptr) return step;
    std::string stage;
    {
      std::lock_guard<std::mutex> lock(state->progress->mutex);
      stage = state->progress->stage;
    }
    using Stage = pmenu::SetupUpdateStep::Stage;
    step.stage = stage == "Downloading"  ? Stage::Download
                 : stage == "Checking"   ? Stage::Check
                 : stage == "Unpacking"  ? Stage::Unpack
                 : stage == "Installing" ? Stage::Exchange   // (its last one: so it stays until the answer is there)
                                         : Stage::Other;
    step.done = state->progress->done.load();
    step.total = state->progress->total.load();
    return step;
  };
  // (The updater looks at it for the last time before it begins to exchange files: one that comes later does nothing.)
  updates.cancel = [state] {
    if (state->progress != nullptr) state->progress->cancel.store(true);
  };
  updates.installed = [state](pmenu::SetupUpdateResult& answer) {
    if (state->install.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
    if (const char* v = std::getenv("RL_UPDATE_LATE"); v != nullptr && update::HasStandIn()) {
      static const auto ready = std::chrono::steady_clock::now();
      if (std::chrono::steady_clock::now() - ready < std::chrono::seconds(std::atoi(v))) return false;
    }
    update::InstallResult result = state->install.get();
    state->progress.reset();
    answer.ok = result.ok;
    answer.message = std::move(result.message);
    return true;
  };
  updates.files_changed = [folder] { return update::Waiting(folder); };
  updates.restart = [folder](std::string* why) {
    ForgetTestScripts();
    // As this one was started (--data_root and the like), but not into the set-up window again.
    return update::Relaunch(Config(), folder, SetupArguments(), why);
  };
  updates.open_page = [](const std::string& url) { return update::OpenInBrowser(Config(), url); };
  return updates;
}

bool TestPresses(const char* button) {
  static const std::string wanted = [] {
    const char* const v = pmenu::update::HasStandIn() ? std::getenv("RL_UPDATE_AUTO") : nullptr;
    return "," + std::string(v != nullptr ? v : "") + ",";
  }();
  return wanted.find("," + std::string(button) + ",") != std::string::npos;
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
    const pmenu::update::Release& r = *Poll();
    REXLOG_WARN("update: RL_TEST_UPDATE_CHECK: {}, tag '{}', page '{}', bundle '{}', checksum '{}'",
                r.status == pmenu::update::Release::Status::kNewer      ? "newer"
                : r.status == pmenu::update::Release::Status::kUpToDate ? "up to date"
                                                                         : "no answer",
                r.tag, r.page_url, r.zip_url, r.sha_url);
    if (r.status == pmenu::update::Release::Status::kNewer && std::getenv("RL_TEST_UPDATE_RESTART") != nullptr &&
        QuitAndUpdate()) {
      quit();
    }
  }
}

}  // namespace rl_updates
