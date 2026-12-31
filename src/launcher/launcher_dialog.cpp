/**
 * @file        launcher_dialog.cpp
 * @brief       The set-up window's screens (see the header). UI thread throughout; the work runs on worker_.
 */
#include "launcher/launcher_dialog.h"

#include <imgui.h>
#include <ports_menu/setup_look.h>
#include <rex/filesystem.h>
#include <rex/logging.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>
#include <system_error>

namespace rally::launcher {

using pmenu::setup_button;
using pmenu::setup_foot;
using pmenu::setup_text;
using pmenu::Tone;

namespace {

// The file dialogs and the archive reader (Windows' own tar.exe) exist on Windows only; on the
// other systems the window offers what works there: a typed path and the gamedata folder.
#ifdef _WIN32
constexpr bool kOnWindows = true;
#else
constexpr bool kOnWindows = false;
#endif

std::string Utf8(const std::filesystem::path& p) { return rex::path_to_utf8(p); }

std::string Trim(std::string s) {
  const auto not_space = [](unsigned char c) { return !std::isspace(c); };
  s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
  s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
  if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
    s = s.substr(1, s.size() - 2);
  }
  return s;
}

// The key's state as the drawer fed it, whatever ImGui's key ownership says:
// ImGui's own navigation takes Esc and the gamepad's B for "cancel" and
// IsKeyPressed then answers false to everyone else.
bool RawDown(ImGuiKey key) { return ImGui::GetIO().KeysData[key - ImGuiKey_NamedKey_BEGIN].Down; }

}  // namespace

LauncherDialog::LauncherDialog(rex::ui::ImGuiDrawer* drawer, Env env) : ImGuiDialog(drawer), env_(std::move(env)) {
  instance_ = this;
  // The window was asked for (--rally_setup, --update) with a game already in place: the Setup and Updates pages then
  // have a Play button for it.
  play_existing_ = env_.reason == Reason::kAsked && GameInPlace(env_.current_root);
  if (!env_.auto_source.empty()) {
    return;  // the scripted route builds its own list in OnDraw
  }
  if (!env_.gamedata.files.empty()) {
    SourceRow row;
    row.path = env_.gamedata.dir;
    row.automatic = true;
    row.text = "gamedata\\  (" + std::to_string(env_.gamedata.files.size()) + " file(s), " +
               FormatBytes(env_.gamedata.bytes) + ")";
    sources_.push_back(std::move(row));
  }
}

LauncherDialog::~LauncherDialog() {
  if (worker_.joinable()) {
    if (progress_) {
      progress_->cancel.store(true);
    }
    worker_.join();
  }
  if (instance_ == this) {
    instance_ = nullptr;
  }
}

void LauncherDialog::OnClose() {
  if (instance_ == this) {
    instance_ = nullptr;
  }
}

void LauncherDialog::OnDraw(ImGuiIO& io) {
  if (!auto_started_ && !env_.auto_source.empty()) {
    auto_started_ = true;
    REXLOG_WARN("Launcher: scripted set-up from {}", Utf8(env_.auto_source));
    // A scripted run over the gamedata folder itself has read everything in it:
    // record the stamp, so the next start does not offer the same files as new.
    std::error_code ec;
    const bool covers_gamedata = std::filesystem::equivalent(env_.auto_source, env_.base_dir / "gamedata", ec) && !ec;
    StartInstall({env_.auto_source}, covers_gamedata, env_.auto_no_copy);
  }
  if (env_.open_update && !update_opened_ && env_.auto_source.empty()) {
    update_opened_ = true;
    GoTo(Page::kUpdate);
    StartUpdateCheck();
  }
  PollPicker();
  PollWorker();
  // RL_SETUP_INPUT_LOG=1: what the window saw of the mouse, for "I clicked and nothing happened" reports.
  static const bool log_input = std::getenv("RL_SETUP_INPUT_LOG") != nullptr;
  if (log_input) {
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
      REXLOG_WARN("Launcher: input: mouse down at {:.0f},{:.0f} (frame {})", io.MousePos.x, io.MousePos.y,
                  ImGui::GetFrameCount());
    }
    if (ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
      REXLOG_WARN("Launcher: input: mouse up at {:.0f},{:.0f} (frame {}){}", io.MousePos.x, io.MousePos.y,
                  ImGui::GetFrameCount(), after_release_ ? ", an action is waiting" : "");
    }
  }
  {
    const bool back_down = RawDown(ImGuiKey_GamepadFaceRight) || RawDown(ImGuiKey_Escape);
    back_pressed_ = back_down && !back_was_down_ && !ImGui::IsAnyItemActive();
    back_was_down_ = back_down;
  }
  if (after_release_) {
    bool held = false;
    for (ImGuiKey key : {ImGuiKey_GamepadFaceDown, ImGuiKey_GamepadFaceRight, ImGuiKey_Enter, ImGuiKey_KeypadEnter,
                         ImGuiKey_Space, ImGuiKey_Escape}) {
      held = held || RawDown(key);
    }
    if (!held) {
      auto action = std::move(after_release_);
      after_release_ = nullptr;
      action();
      return;  // the action may have closed the dialog
    }
  }

  // The window, its look and its font are the menu library's; the pages are plain ImGui and its helpers.
  pmenu::SetupLook look;
  look.display = io.DisplaySize;
  look.font = env_.pick_font ? env_.pick_font(io.DisplaySize) : nullptr;
  look.page = int(page_);
  look.take_focus = focus_pending_;
  const std::string title = "SEGA Rally Online Arcade (recompiled) v" + env_.version + "##rally_launcher";
  pmenu::SetupWindow window(title.c_str(), look);
  switch (page_) {
    case Page::kSetup:
      DrawSetup();
      break;
    case Page::kWorking:
      DrawWorking();
      break;
    case Page::kDone:
      DrawDone();
      break;
    case Page::kUpdate:
      DrawUpdate();
      break;
  }
}

void LauncherDialog::GoTo(Page page) {
  page_ = page;
  focus_pending_ = true;
}

void LauncherDialog::FocusHere() { pmenu::setup_focus(focus_pending_); }

bool LauncherDialog::BackPressed() const { return !after_release_ && back_pressed_; }

void LauncherDialog::AfterRelease(std::function<void()> action) {
  if (std::getenv("RL_SETUP_INPUT_LOG") != nullptr) {
    REXLOG_WARN("Launcher: input: a button was pressed (frame {}){}", ImGui::GetFrameCount(),
                after_release_ ? "; ignored, an earlier action is still waiting" : "");
  }
  if (!after_release_) {
    after_release_ = std::move(action);
  }
}

void LauncherDialog::AddSource(const std::filesystem::path& path) {
  if (page_ == Page::kWorking || path.empty()) {
    return;
  }
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) {
    status_ = "Not found: " + Utf8(path);
    return;
  }
  for (const auto& row : sources_) {
    if (row.path == path) {
      status_ = Utf8(path) + " is in the list already.";
      return;
    }
  }
  SourceRow row;
  row.path = path;
  if (std::filesystem::is_directory(path, ec)) {
    row.text = Utf8(path) + "  (folder)";
  } else {
    row.text = Utf8(path) + "  (" + FormatBytes(uint64_t(std::filesystem::file_size(path, ec))) + ")";
  }
  sources_.push_back(std::move(row));
  status_.clear();
  preview_dirty_ = true;
  REXLOG_WARN("Launcher: added source {}", Utf8(path));
  if (page_ == Page::kDone) {
    GoTo(Page::kSetup);
  }
}

void LauncherDialog::AddTyped() {
  const std::string typed = Trim(path_buffer_);
  if (!typed.empty()) {
    AddSource(rex::to_path(typed));
    path_buffer_[0] = 0;
  }
}

void LauncherDialog::DrawSetup() {
  switch (env_.reason) {
    case Reason::kNewFiles:
      setup_text(
          "New files were found in the gamedata folder since the last "
          "set-up. Install them now?");
      break;
    case Reason::kAsked:
      setup_text(
          "Set-up. Add your game files, then press Install (puts the game where this program looks for it) or Play "
          "from where it is.");
      break;
    case Reason::kGameMissing:
      setup_text("The game you chose to play from is not there any more:\n" + Utf8(env_.missing_game_path) +
                     "\nPut it back where it was and start again, or add your game files below.",
                 Tone::Marker);
      break;
    case Reason::kNoGame:
      setup_text("This program runs from your own copy of SEGA Rally Online Arcade (Xbox 360, Xbox Live Arcade). Put it in the "
                 "gamedata folder (" +
                 Utf8(env_.base_dir / "gamedata") +
                 "), or add it here: the game package copied off your console (a file with a long hexadecimal "
                 "name)" +
                 std::string(kOnWindows ? ", a folder it was unpacked to, or a zip / 7z / rar file holding either."
                                        : " or a folder it was unpacked to.") +
                 " Files are recognised by what they hold, not by name.");
      break;
  }
  if (!env_.old_saves.empty()) {
    ImGui::Spacing();
    setup_text(env_.old_saves, Tone::Marker);
  }
  ImGui::Spacing();
  if (env_.reason == Reason::kNewFiles && !env_.gamedata.fresh.empty()) {
    setup_text("New or changed:", Tone::Dim);
    const size_t shown = std::min<size_t>(env_.gamedata.fresh.size(), 5);
    for (size_t i = 0; i < shown; ++i) {
      ImGui::BulletText("%s", env_.gamedata.fresh[i].c_str());
    }
    if (env_.gamedata.fresh.size() > shown) {
      setup_text("   and " + std::to_string(env_.gamedata.fresh.size() - shown) + " more", Tone::Dim);
    }
    ImGui::Spacing();
  }

  const bool busy = picker_.pending();
  ImGui::BeginDisabled(busy);
  if (sources_.empty()) {
    FocusHere();
  }
  if (preview_dirty_) {
    preview_dirty_ = false;
    std::vector<std::filesystem::path> paths;
    for (const auto& row : sources_) {
      paths.push_back(row.path);
    }
    preview_ = paths.empty() ? InPlaceGame{} : FindInPlaceGame(paths, env_.images);
  }
  if (kOnWindows) {
    if (setup_button("Add a file...")) {
      picker_.Open(env_.native_window, false, "Pick your SEGA Rally Online Arcade package (or an archive holding it)");
    }
    ImGui::SameLine();
    if (setup_button("Add a folder...")) {
      picker_.Open(env_.native_window, true, "Pick the folder that holds your game files");
    }
    ImGui::SameLine();
    setup_text("or drop a file on this window", Tone::Dim);
    setup_text("Or type a path:");
  } else {
    setup_text("Type or paste the path of your game package, or of the folder it was unpacked to:");
  }
  ImGui::SetNextItemWidth(-pmenu::setup_button_width("Add") - ImGui::GetStyle().ItemSpacing.x);
  const bool entered =
      pmenu::setup_input("##path", path_buffer_, sizeof(path_buffer_), ImGuiInputTextFlags_EnterReturnsTrue);
  ImGui::SameLine();
  if (setup_button("Add") || entered) {
    AddTyped();
  }
  ImGui::EndDisabled();
  ImGui::Spacing();

  setup_text(sources_.empty() ? "Nothing to read yet." : "Will be read:");
  const bool offer_in_place = preview_.available && !sources_.empty();
  // The player is only asked "which way" when the new files are the first game;
  // later additions keep the way in use.
  const bool keep_way = env_.reason == Reason::kNewFiles && env_.current_is_in_place;
  const std::string only_read = "Your files are only read, never changed or moved.";
  std::string which_way;
  if (offer_in_place && !keep_way) {
    which_way = "Install copies the game (about 1.3 GB) into " + Utf8(env_.assets_dir.filename()) +
                " and plays from there. Play from where it is copies nothing and plays from " + Utf8(preview_.path) +
                ", which must stay where it is.";
  }
  // The list has what these two leave of the page.
  const float below = pmenu::setup_text_height(only_read) + pmenu::setup_text_height(which_way);
  if (ImGui::BeginChild("##sources", ImVec2(0, pmenu::setup_list_height(below)), ImGuiChildFlags_Borders)) {
    int remove = -1;
    for (size_t i = 0; i < sources_.size(); ++i) {
      ImGui::PushID(int(i));
      if (pmenu::setup_list_row(sources_[i].text, sources_[i].automatic ? nullptr : "Remove")) {
        remove = int(i);
      }
      ImGui::PopID();
    }
    if (remove >= 0) {
      sources_.erase(sources_.begin() + remove);
      preview_dirty_ = true;
    }
  }
  ImGui::EndChild();
  setup_text(only_read, Tone::Dim);
  setup_text(which_way, Tone::Dim);
  setup_foot();
  setup_text(status_, Tone::Marker);   // here, so that it is always in sight
  ImGui::BeginDisabled(sources_.empty() || busy);
  if (!sources_.empty()) {
    FocusHere();
  }
  const auto start = [this](bool no_copy) {
    std::vector<std::filesystem::path> paths;
    bool stamp = false;
    for (const auto& row : sources_) {
      paths.push_back(row.path);
      stamp = stamp || row.automatic;
    }
    StartInstall(std::move(paths), stamp, no_copy);
  };
  if (keep_way) {
    if (setup_button("Add the new files")) {
      start(true);
    }
  } else {
    if (setup_button("Install")) {
      start(false);
    }
    if (offer_in_place) {
      ImGui::SameLine();
      if (setup_button("Play from where it is")) {
        start(true);
      }
    }
  }
  ImGui::EndDisabled();
  ImGui::SameLine();
  if (env_.reason == Reason::kGameMissing && GameInPlace(env_.assets_dir)) {
    if (setup_button("Play the installed copy")) {
      REXLOG_WARN("Launcher: the remembered game path is missing; playing the installed copy");
      AfterRelease([this] { FinishPlay(); });
    }
    ImGui::SameLine();
  }
  if (play_existing_ && !files_changed_) {
    if (setup_button("Play")) {
      AfterRelease([this] { FinishPlay(); });
    }
    ImGui::SameLine();
  }
  if (env_.reason == Reason::kNewFiles) {
    if (setup_button("Skip")) {
      WriteGamedataStamp(env_.base_dir, env_.gamedata);
      REXLOG_WARN("Launcher: new files in gamedata skipped; recorded as seen");
      AfterRelease([this] { FinishPlay(); });
    }
    ImGui::SameLine();
  }
  if (env_.no_updates.empty()) {
    if (setup_button("Check for updates")) {
      AfterRelease([this] {
        GoTo(Page::kUpdate);
        StartUpdateCheck();
      });
    }
    ImGui::SameLine();
  }
  if (setup_button("Quit")) {
    if (env_.on_quit) {
      env_.on_quit();
    }
  }
  if (!env_.no_updates.empty()) {
    ImGui::SameLine();
    setup_text(env_.no_updates, Tone::Dim);   // under the buttons where it does not fit beside them
  }
}

void LauncherDialog::DrawWorking() {
  setup_text("Installing your game files...");
  ImGui::Spacing();
  if (ImGui::BeginChild("##log", ImVec2(0, pmenu::setup_list_height(0.0f)), ImGuiChildFlags_Borders)) {
    const size_t first = log_.size() > 300 ? log_.size() - 300 : 0;
    for (size_t i = first; i < log_.size(); ++i) {
      setup_text(log_[i]);
    }
    if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - ImGui::GetTextLineHeight() * 2.0f) {
      ImGui::SetScrollHereY(1.0f);
    }
  }
  ImGui::EndChild();
  setup_foot();
  pmenu::setup_line(current_, Tone::Dim);   // always one line, so that the button stays where it is
  if (fraction_ >= 0.0f) {
    char label[32];
    std::snprintf(label, sizeof(label), "%.0f%%", fraction_ * 100.0f);
    pmenu::setup_progress(fraction_, label);
  } else {
    pmenu::setup_progress(-1.0f, "working...");
  }
  FocusHere();
  if (setup_button("Cancel") || BackPressed()) {
    if (progress_) {
      progress_->cancel.store(true);
    }
  }
}

void LauncherDialog::DrawDone() {
  using Status = InstallResult::Status;
  const Tone tone = result_.status == Status::kOk ? Tone::Good
                    : (result_.status == Status::kNoGame || result_.status == Status::kNothing ||
                       result_.status == Status::kCancelled)
                        ? Tone::Marker
                        : Tone::Bad;
  setup_text(result_.headline, tone);
  ImGui::Spacing();
  if (ImGui::BeginChild("##summary", ImVec2(0, pmenu::setup_list_height(0.0f)), ImGuiChildFlags_Borders)) {
    for (const auto& [level, text] : result_.lines) {
      if (text == result_.headline) {
        continue;
      }
      setup_text(text, level == Level::kInfo   ? Tone::Normal
                       : level == Level::kOk   ? Tone::Good
                       : level == Level::kWarn ? Tone::Marker
                                               : Tone::Bad);
    }
  }
  ImGui::EndChild();
  setup_foot();
  const bool can_play = GameInPlace(PlayRoot()) && env_.on_play;
  if (can_play) {
    FocusHere();
    if (setup_button("Play")) {
      AfterRelease([this] { FinishPlay(); });
    }
    ImGui::SameLine();
  } else {
    FocusHere();
  }
  if (setup_button("Add more files") || (!can_play && BackPressed())) {
    status_.clear();
    GoTo(Page::kSetup);
  }
  ImGui::SameLine();
  if (setup_button("Quit")) {
    if (env_.on_quit) {
      env_.on_quit();
    }
  }
}

std::filesystem::path LauncherDialog::PlayRoot() const {
  if (!result_.play_root.empty()) {
    return result_.play_root;
  }
  return !env_.current_root.empty() ? env_.current_root : env_.assets_dir;
}

void LauncherDialog::StartInstall(std::vector<std::filesystem::path> sources, bool records_stamp, bool no_copy) {
  if (worker_.joinable()) {
    return;
  }
  progress_ = std::make_unique<Progress>();
  worker_done_.store(false);
  records_stamp_ = records_stamp;
  result_ = {};
  log_.clear();
  current_.clear();
  fraction_ = -1.0f;
  GoTo(Page::kWorking);
  InstallOptions options;
  options.sources = std::move(sources);
  options.exe_dir = env_.exe_dir;
  options.assets_dir = env_.assets_dir;
  options.current_root = env_.current_root;
  options.no_copy = no_copy;
  options.images = env_.images;
  REXLOG_WARN("Launcher: {} started from {} source(s); game {}",
              no_copy ? "set-up (play from where it is)" : "install", options.sources.size(),
              no_copy ? std::string("stays where it is") : "into " + Utf8(env_.assets_dir));
  Progress* progress = progress_.get();
  worker_ = std::thread([this, options = std::move(options), progress] {
    try {
      result_ = RunInstall(options, *progress);
    } catch (const std::exception& e) {
      result_ = {};
      result_.headline = std::string("The install stopped on an error: ") + e.what();
    } catch (...) {
      result_ = {};
      result_.headline = "The install stopped on an unknown error.";
    }
    worker_done_.store(true);
  });
}

void LauncherDialog::PollWorker() {
  if (!worker_.joinable()) {
    return;
  }
  if (progress_) {
    log_ = progress_->Snapshot(fraction_, current_);
  }
  if (!worker_done_.load()) {
    return;
  }
  worker_.join();
  using Status = InstallResult::Status;
  const char* name = "failed";
  switch (result_.status) {
    case Status::kOk:
      name = "ok";
      break;
    case Status::kNoGame:
      name = "no game";
      break;
    case Status::kNothing:
      name = "nothing found";
      break;
    case Status::kRefused:
      name = "refused";
      break;
    case Status::kFailed:
      name = "failed";
      break;
    case Status::kCancelled:
      name = "cancelled";
      break;
  }
  REXLOG_WARN("Launcher: install finished: {} ({})", name, result_.headline);
  if (records_stamp_ &&
      (result_.status == Status::kOk || result_.status == Status::kNoGame || result_.status == Status::kNothing)) {
    if (WriteGamedataStamp(env_.base_dir, env_.gamedata)) {
      REXLOG_WARN("Launcher: gamedata recorded as processed");
    }
  }
  if (result_.status == Status::kOk && env_.on_remember_game) {
    if (result_.remember == InstallResult::Remember::kSet) {
      env_.on_remember_game(result_.play_root);
    } else if (result_.remember == InstallResult::Remember::kClear) {
      env_.on_remember_game({});
    }
  }
  if (result_.status == Status::kOk || result_.status == Status::kNoGame || result_.status == Status::kNothing) {
    // What was read is done with: "Add more files" starts a fresh list (a
    // failed or cancelled run keeps it).
    sources_.clear();
    preview_dirty_ = true;
    env_.reason = Reason::kAsked;
    env_.current_is_in_place = result_.remember == InstallResult::Remember::kSet ||
                               (result_.remember == InstallResult::Remember::kKeep && env_.current_is_in_place);
  }
  GoTo(Page::kDone);
  if (!env_.auto_source.empty()) {
    // RL_SETUP_STAY=1: the scripted route stays on the Done page after it worked too, so that the page can be looked
    // at (a test switch; Play then starts the game as it does after a set-up by hand).
    static const bool stay = std::getenv("RL_SETUP_STAY") != nullptr;
    if (result_.status == Status::kOk && GameInPlace(PlayRoot()) && stay) {
      REXLOG_WARN("Launcher: RL_SETUP_STAY set; the scripted set-up stays on the result page");
    } else if (result_.status == Status::kOk && GameInPlace(PlayRoot())) {
      FinishPlay();
    } else {
      REXLOG_WARN("Launcher: the scripted set-up did not produce a game ({}); staying on the result page", name);
    }
  }
}

void LauncherDialog::PollPicker() {
  std::filesystem::path picked;
  std::string error;
  switch (picker_.Poll(picked, error)) {
    case PickState::kPicked:
      AddSource(picked);
      break;
    case PickState::kFailed:
      status_ = error;
      break;
    default:
      break;
  }
}

void LauncherDialog::FinishPlay() {
  if (files_changed_) {  // from whichever page: not this program with another version's files
    REXLOG_WARN("Launcher: the program's files have changed; it is not started before a restart");
    GoTo(Page::kUpdate);
    return;
  }
  if (env_.on_play) {
    auto play = std::move(env_.on_play);
    env_.on_play = nullptr;
    play(PlayRoot());
  }
  Close();
}

}  // namespace rally::launcher
