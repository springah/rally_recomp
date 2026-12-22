/**
 * @file        launcher_update_page.cpp
 * @brief       The set-up window's Updates page: check, download and install, restart (daytona_recomp's, there in
 *              launcher_dialog.cpp). The work is src/update/self_update.h's. UI thread throughout.
 */
#include "launcher/launcher_dialog.h"

#include "rl_updates.h"

#include <imgui.h>
#include <rex/logging.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <mutex>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace rally::launcher {

#ifdef _WIN32
namespace {

// One argument, quoted so that the new program reads it back as it was (the C runtime's rules: a backslash counts only
// in front of a quote).
void AppendArgument(std::wstring& command, const std::wstring& argument) {
  command += L" \"";
  size_t backslashes = 0;
  for (const wchar_t c : argument) {
    if (c == L'\\') {
      ++backslashes;
      continue;
    }
    command.append(c == L'"' ? backslashes * 2 + 1 : backslashes, L'\\');
    backslashes = 0;
    command += c;
  }
  command.append(backslashes * 2, L'\\');
  command += L'"';
}

// This run's arguments (--data_root and the like stay as they were), without those that say what the set-up window is
// to do: they were for this start.
std::wstring KeptArguments() {
  std::wstring kept;
  int count = 0;
  wchar_t** const all = CommandLineToArgvW(GetCommandLineW(), &count);
  for (int i = 1; all != nullptr && i < count; ++i) {
    const std::wstring argument = all[i];
    const std::wstring name = argument.substr(0, argument.find(L'='));
    if (name == L"--update" || name == L"--rally_setup" || name == L"--rally_setup_no_copy") {
      continue;
    }
    if (name == L"--rally_setup_source") {
      i += name.size() == argument.size() ? 1 : 0;  // its value is the next one
      continue;
    }
    AppendArgument(kept, argument);
  }
  LocalFree(all);
  return kept;
}

}  // namespace
#endif

bool Restart(const std::filesystem::path& exe, bool on_update_page) {
#ifdef _WIN32
  std::wstring command = L"\"" + exe.wstring() + L"\"" + KeptArguments() + (on_update_page ? L" --update" : L"");
  // Test switches belong to the run they were set for: scripted presses must not reach the Updates page of the new
  // program.
  for (const wchar_t* name : {L"RL_AUTOPILOT_SCRIPT", L"MNK_KEY_SCRIPT", L"REX_PAD_SCRIPT", L"RL_MENU_SCRIPT",
                              L"RL_KEY_TEST", L"RL_TEST_UPDATE_CHECK", L"RL_TEST_UPDATE_RESTART",
                              L"RL_TEST_UPDATE_CLOSE"}) {
    SetEnvironmentVariableW(name, nullptr);
  }
  STARTUPINFOW startup = {};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process = {};
  if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process)) {
    REXLOG_WARN("update: could not start the program again (error {})", GetLastError());
    return false;
  }
  REXLOG_WARN("update: started the program again{}: {} argument character(s) kept (process {})",
              on_update_page ? " with --update" : "", KeptArguments().size(), process.dwProcessId);
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  return true;
#else
  (void)exe;
  (void)on_update_page;
  return false;
#endif
}

bool RestartOnUpdatePage() {
#ifdef _WIN32
  wchar_t exe[MAX_PATH * 4] = {};
  const DWORD length = GetModuleFileNameW(nullptr, exe, DWORD(std::size(exe)));
  return length != 0 && length < std::size(exe) && Restart(exe, true);
#else
  return false;
#endif
}

// ---------------------------------------------------------------- closing during an install

bool LauncherDialog::InstallGoesOn() const {
  return update_install_.valid() && update_install_.wait_for(std::chrono::seconds(0)) != std::future_status::ready;
}

bool LauncherDialog::HoldsClose() {
  if (!InstallGoesOn()) {
    return false;
  }
  const auto now = std::chrono::steady_clock::now();
  if (!close_asked_) {
    close_asked_ = now;
    update_progress_->cancel.store(true);  // ends a download at once; the files being exchanged are not left half way
    REXLOG_WARN("Launcher: asked to close during an update; closing once it has stopped or is in place");
  }
  return now - *close_asked_ < kLongestHold;
}

bool LauncherDialog::CloseDue() const {
  return close_asked_ && (!InstallGoesOn() || std::chrono::steady_clock::now() - *close_asked_ >= kLongestHold);
}

namespace {

#ifdef _WIN32
constexpr bool kOnWindows = true;
#else
constexpr bool kOnWindows = false;
#endif

// What a player does with a newer release where this program does not install it by itself.
#ifdef _WIN32
constexpr const char* kUpdateByHand = "That release has no download this program can install by itself.";
#else
constexpr const char* kUpdateByHand =
    "This program does not install it by itself on this system: download the new version from the release page.";
#endif

const ImVec4 kWarn(1.0f, 0.75f, 0.45f, 1.0f);
const ImVec4 kGood(0.6f, 1.0f, 0.6f, 1.0f);
const ImVec4 kBad(1.0f, 0.6f, 0.5f, 1.0f);

void WrappedText(const std::string& text) { ImGui::TextWrapped("%s", text.c_str()); }

// RL_TEST_UPDATE_INSTALL=1: as if "Download and install" was pressed, once. Only with the updater's stand-in server
// (RECOMP_UPDATE_TEST_URL): a test never installs a real release.
bool TestInstall() {
  static bool wanted = std::getenv("RL_TEST_UPDATE_INSTALL") != nullptr &&
                       std::getenv("RECOMP_UPDATE_TEST_URL") != nullptr;
  const bool now = wanted;
  wanted = false;
  return now;
}

}  // namespace

void LauncherDialog::StartUpdateCheck() {
  if (update_check_.valid() || update_install_.valid()) {
    return;
  }
  update_answered_ = false;
  update_installed_ = false;
  // Before the game runs, the only network request this program makes, and only from here.
  update_check_ = recomp::update::Check(env_.update);
}

void LauncherDialog::DrawUpdate() {
  using Status = recomp::update::Release::Status;
  const auto ready = [](auto& future) {
    return future.valid() && future.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
  };
  if (ready(update_check_)) {
    update_release_ = update_check_.get();
    update_answered_ = true;
    REXLOG_WARN("Launcher: update check: {}", update_release_.message);
  }
  if (ready(update_install_)) {
    update_result_ = update_install_.get();
    update_installed_ = true;
    update_progress_.reset();
    focus_pending_ = true;
    rl_updates::EndInstall();
    REXLOG_WARN("Launcher: update install: {}", update_result_.message);
  }
  if (CloseDue() && env_.on_quit) {
    env_.on_quit();
    return;
  }
  const bool checking = update_check_.valid();
  const bool installing = update_install_.valid();

  ImGui::TextUnformatted("Updates");
  ImGui::Separator();
  ImGui::Spacing();
  if (checking) {
    ImGui::TextUnformatted("Asking GitHub for the newest release...");
    ImGui::ProgressBar(-1.0f * float(ImGui::GetTime()), ImVec2(-1, 0), "checking...");
  } else if (installing) {
    std::string stage;
    {
      std::lock_guard<std::mutex> lock(update_progress_->mutex);
      stage = update_progress_->stage;
    }
    const double done = double(update_progress_->done.load()) / (1024.0 * 1024.0);
    const double total = double(update_progress_->total.load()) / (1024.0 * 1024.0);
    ImGui::Text("%s %s...", stage.c_str(), update_release_.tag.c_str());
    if (stage == "Downloading" && total > 0.0) {
      char label[64];
      std::snprintf(label, sizeof(label), "%.1f of %.1f MB", done, total);
      ImGui::ProgressBar(float(done / total), ImVec2(-1, 0), label);
    } else {
      ImGui::ProgressBar(-1.0f * float(ImGui::GetTime()), ImVec2(-1, 0), "working...");
    }
    // RL_TEST_UPDATE_CLOSE=<stage>, for a check: this page's own way out, taken at that stage ("Downloading",
    // "Unpacking", "Installing"). Only with the updater's stand-in server.
    static const char* const test_close =
        std::getenv("RECOMP_UPDATE_TEST_URL") != nullptr ? std::getenv("RL_TEST_UPDATE_CLOSE") : nullptr;
    if (test_close != nullptr && !close_asked_ && stage == test_close && env_.on_quit) {
      env_.on_quit();
    }
    if (close_asked_) {
      WrappedText("Closing in a moment, once the files are in order. Please do not end the program.");
    } else {
      FocusHere();
      if (ImGui::Button("Cancel") || BackPressed()) {
        update_progress_->cancel.store(true);
      }
    }
  } else if (update_installed_) {
    ImGui::PushStyleColor(ImGuiCol_Text, update_result_.ok ? kGood : kBad);
    WrappedText(update_result_.message);
    ImGui::PopStyleColor();
    ImGui::Spacing();
    if (update_result_.ok) {
      FocusHere();
      if (ImGui::Button("Restart now")) {
        AfterRelease([this] {
          if (Restart(env_.exe_dir / env_.update.exe_name, false)) {
            REXLOG_WARN("Launcher: the updated program was started; closing this one");
            if (env_.on_quit) {
              env_.on_quit();
            }
          } else {
            update_result_.ok = false;
            update_result_.message = "The new program could not be started; close this window and start it yourself.";
          }
        });
      }
      ImGui::SameLine();
    }
  } else if (update_answered_) {
    const ImVec4 colour = update_release_.status == Status::kNewer      ? kGood
                          : update_release_.status == Status::kUpToDate ? ImGui::GetStyleColorVec4(ImGuiCol_Text)
                                                                        : kWarn;
    ImGui::PushStyleColor(ImGuiCol_Text, colour);
    WrappedText(update_release_.message);
    ImGui::PopStyleColor();
    ImGui::Spacing();
    if (update_release_.status == Status::kNewer) {
      const bool installable = !update_release_.zip_url.empty() && !update_release_.sha_url.empty();
      if (installable) {
        WrappedText("Download and install replaces " + env_.update.exe_name +
                    " and the files that came with it. Your game files, saved games and rally.ini are not touched.");
        // The cursor does NOT start here (it starts on "Back", below): this window can come to the front while the
        // player is typing somewhere else, and a stray Enter must not start an install.
        if (ImGui::Button("Download and install") || TestInstall()) {
          AfterRelease([this] {
            if (!rl_updates::BeginInstall()) {
              update_release_.status = Status::kError;
              update_release_.message = "Another window of this program is installing an update.";
              return;
            }
            update_progress_ = std::make_shared<recomp::update::Progress>();
            update_install_ =
                recomp::update::DownloadAndInstall(env_.update, update_release_, env_.exe_dir, update_progress_);
          });
        }
        ImGui::SameLine();
      } else {
        WrappedText(kUpdateByHand);
        if (!kOnWindows) {
          ImGui::TextDisabled("%s", update_release_.page_url.c_str());
        }
        FocusHere();
      }
      if (ImGui::Button("Open the release page")) {
        const bool opened = recomp::update::OpenInBrowser(env_.update, update_release_.page_url);
        REXLOG_WARN("Launcher: update check: the release page {} {}", update_release_.page_url,
                    opened ? "was handed to the browser" : "could not be opened");
        if (!opened) {
          update_release_.status = Status::kError;
          update_release_.message = "Could not open a browser: " + update_release_.page_url;
        }
      }
      ImGui::SameLine();
    } else {
      FocusHere();
      if (ImGui::Button("Check again")) {
        AfterRelease([this] { StartUpdateCheck(); });
      }
      ImGui::SameLine();
    }
  }
  if (!checking && !installing) {
    // "Back" has the cursor before the check has answered, and when the answer offers an install (see above).
    const bool install_offered = update_answered_ && !update_installed_ && update_release_.status == Status::kNewer &&
                                 !update_release_.zip_url.empty() && !update_release_.sha_url.empty();
    if ((!update_answered_ && !update_installed_) || install_offered) {
      FocusHere();
    }
    if (ImGui::Button("Back") || BackPressed()) {
      AfterRelease([this] { GoTo(Page::kSetup); });
    }
    // Nothing to install (or the player chose not to): straight into the game that is in place. Not after an update
    // went in: the files on disk are the new version's, so that one is started with "Restart now".
    if (play_existing_ && !(update_installed_ && update_result_.ok)) {
      ImGui::SameLine();
      if (ImGui::Button("Play")) {
        AfterRelease([this] { FinishPlay(); });
      }
    }
  }
}

}  // namespace rally::launcher
