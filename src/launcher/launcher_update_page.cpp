/**
 * @file        launcher_update_page.cpp
 * @brief       The set-up window's Updates page: check, download and install, restart (daytona_recomp's, there in
 *              launcher_dialog.cpp). The work is src/update/self_update.h's. UI thread throughout.
 */
#include "launcher/launcher_dialog.h"

#include <imgui.h>
#include <rex/filesystem.h>
#include <rex/logging.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace rally::launcher {

#ifdef _WIN32
namespace {

// Test switches belong to the run they were set for: scripted presses must not reach the Updates page, or the updated
// program.
void ForgetTestScripts() {
  for (const wchar_t* name : {L"RL_AUTOPILOT_SCRIPT", L"MNK_KEY_SCRIPT", L"REX_PAD_SCRIPT", L"RL_MENU_SCRIPT",
                              L"RL_KEY_TEST", L"RL_TEST_UPDATE_CHECK", L"RL_TEST_UPDATE_RESTART", L"RL_UPDATE_AUTO"}) {
    SetEnvironmentVariableW(name, nullptr);
  }
}

}  // namespace
#endif

const std::vector<std::string>& SetupArguments() {
  static const std::vector<std::string> names = {"--update", "--rally_setup", "--rally_setup_source=",
                                                 "--rally_setup_no_copy"};
  return names;
}

bool RestartOnUpdatePage(const recomp::update::Config& updater) {
#ifdef _WIN32
  ForgetTestScripts();
  SetEnvironmentVariableW(L"RL_QUIT_AFTER", nullptr);
  // --data_root and the like stay as they were; what was said about the set-up window was for this start.
  const bool started = recomp::update::Relaunch(updater, rex::filesystem::GetExecutableFolder(), SetupArguments(), nullptr,
                                                {"--update"});
  REXLOG_WARN("update: {}", started ? "started the program again with --update"
                                    : "could not start the program again with --update");
  return started;
#else
  (void)updater;
  return false;
#endif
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

// RL_UPDATE_AUTO="install,restart" (test runs, and only with a stand-in for GitHub: RECOMP_UPDATE_TEST_URL): this page's
// buttons as if they were pressed. install: "Download and install"; restart: "Restart now"; cancel: "Cancel" while it
// downloads; quit: the program's own way out while the files are being exchanged. "Open the release page" cannot be.
bool TestPresses(const char* button) {
  static const std::string wanted = [] {
    const char* const v = recomp::update::HasStandIn() ? std::getenv("RL_UPDATE_AUTO") : nullptr;
    return "," + std::string(v != nullptr ? v : "") + ",";
  }();
  return wanted.find("," + std::string(button) + ",") != std::string::npos;
}

}  // namespace

void LauncherDialog::StartUpdateCheck() {
  if (update_check_.valid() || update_install_.valid() || files_changed_) {
    return;  // (files_changed_: the page goes on saying what became of the update)
  }
  update_answered_ = false;
  update_installed_ = false;
  // Before the game runs, the only network request this program makes, and only from here.
  update_check_ = recomp::update::Check(env_.update);
}

LauncherDialog::UpdateState LauncherDialog::TakeUpdateResult() {
  if (update_install_.valid()) {
    if (update_install_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
      return UpdateState::kGoesOn;
    }
    // RL_UPDATE_LATE=<seconds> (test runs, and only with a stand-in for GitHub): the result is taken that much later, as by
    // a window that stood still meanwhile.
    if (const char* v = std::getenv("RL_UPDATE_LATE"); v != nullptr && recomp::update::HasStandIn()) {
      static const auto ready = std::chrono::steady_clock::now();
      if (std::chrono::steady_clock::now() - ready < std::chrono::seconds(std::atoi(v))) {
        return UpdateState::kGoesOn;
      }
    }
    update_result_ = update_install_.get();
    update_installed_ = true;
    update_progress_.reset();
    focus_pending_ = true;
    files_changed_ = recomp::update::Waiting(env_.exe_dir);
    REXLOG_WARN("Launcher: update install: {}{}", update_result_.message,
                files_changed_ ? " (the files are not this program's: no Play from here)" : "");
  }
  return !update_installed_ ? UpdateState::kNone : update_result_.ok ? UpdateState::kDone : UpdateState::kFailed;
}

void LauncherDialog::DrawUpdate() {
  using Status = recomp::update::Release::Status;
  if (update_check_.valid() && update_check_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
    update_release_ = update_check_.get();
    update_answered_ = true;
    REXLOG_WARN("Launcher: update check: {}", update_release_.message);
  }
  TakeUpdateResult();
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
    const bool exchanging = stage == "Installing";
    if (exchanging && TestPresses("quit") && !will_close_ && env_.on_quit) {
      env_.on_quit();
    }
    if (exchanging) {  // too late to cancel; the way out waits for it (MayEnd in main.cpp)
      WrappedText(will_close_ ? "The files are being put in place. This window closes by itself as soon as that is done."
                              : "The files are being put in place.");
    } else {
      FocusHere();
      if (ImGui::Button("Cancel") || BackPressed() || (stage == "Downloading" && done > 0.0 && TestPresses("cancel"))) {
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
      static bool auto_restart = TestPresses("restart");
      const bool restart_now = std::exchange(auto_restart, false);
      if (ImGui::Button("Restart now") || restart_now) {
        AfterRelease([this] {
#ifdef _WIN32
          ForgetTestScripts();
#endif
          // As this one was started (--data_root and the like), but not into the set-up window again.
          std::string why;
          if (recomp::update::Relaunch(env_.update, env_.exe_dir, SetupArguments(), &why)) {
            REXLOG_WARN("Launcher: the updated program was started; closing this one");
            if (env_.on_quit) {
              env_.on_quit();
            }
          } else {
            update_result_.ok = false;
            update_result_.message = why;
            files_changed_ = recomp::update::Waiting(env_.exe_dir);
            focus_pending_ = true;
            REXLOG_WARN("Launcher: update restart: {}", why);
          }
        });
      }
      ImGui::SameLine();
    }
    // The files are not this program's any more: no way from here into the game (Back leads to pages with a Play).
    if (files_changed_) {
      if (!update_result_.ok) {
        FocusHere();
      }
      if (ImGui::Button("Quit") && env_.on_quit) {
        env_.on_quit();
      }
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
        static bool auto_install = TestPresses("install");
        const bool install_now = std::exchange(auto_install, false);
        if (ImGui::Button("Download and install") || install_now) {
          AfterRelease([this] {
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
  if (!checking && !installing && !files_changed_) {
    // "Back" has the cursor before the check has answered, and when the answer offers an install (see above).
    const bool install_offered = update_answered_ && !update_installed_ && update_release_.status == Status::kNewer &&
                                 !update_release_.zip_url.empty() && !update_release_.sha_url.empty();
    if ((!update_answered_ && !update_installed_) || install_offered) {
      FocusHere();
    }
    if (ImGui::Button("Back") || BackPressed()) {
      AfterRelease([this] { GoTo(Page::kSetup); });
    }
    // Nothing to install (or the player chose not to): straight into the game that is in place.
    if (play_existing_) {
      ImGui::SameLine();
      if (ImGui::Button("Play")) {
        AfterRelease([this] { FinishPlay(); });
      }
    }
  }
}

}  // namespace rally::launcher
