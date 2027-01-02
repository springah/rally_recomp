// SEGA Rally Online Arcade -- the pages of the in-game settings menu (rl_menu.h).

#include "rl_menu.h"

#include "rl_data_folder.h"
#include "rl_menu_keys.h"
#include "rl_menu_wheel.h"
#include "rl_plume.h"
#include "rl_settings.h"
#include "rl_updates.h"

#include <ports_menu_rexglue/achievements_page.h>
#include <ports_menu_rexglue/common_settings.h>
#include <ports_menu_rexglue/input_reader.h>
#include <ports_menu_rexglue/keys_page.h>
#include <ports_menu_rexglue/updates_page.h>

#include <rex/filesystem.h>
#include <rex/logging.h>

#include <initializer_list>
#include <utility>
#include <vector>

namespace rl_menu {
namespace {

namespace shared = pmenu::rexglue;
using pmenu::Row;

// What a newer release offers here: Windows installs it, the other systems only show its page.
#ifdef _WIN32
constexpr bool kInstallsUpdates = true;
constexpr const char* kUpdateByHand = "Its files are not up yet. Check again later, or see its page:";
#else
constexpr bool kInstallsUpdates = false;
constexpr const char* kUpdateByHand = "Get the new version from the release page and put it where this one is:";
#endif

shared::UpdateAnswer AnswerOf(const pmenu::update::Release& release) {
  using From = pmenu::update::Release::Status;
  using To = shared::UpdateAnswer::Status;
  shared::UpdateAnswer answer;
  answer.status = release.status == From::kNewer      ? To::Newer
                  : release.status == From::kUpToDate ? To::UpToDate
                                                      : To::Error;
  answer.tag = release.tag;
  answer.page_url = release.page_url;
  answer.message = release.message;
  // GitHub answered, there is nothing up yet: the page would put it down to the internet connection.
  if (answer.message.ends_with("no release is published yet")) answer.message = "No release is published yet";
  // A release is up a little before its files are.
  answer.can_install = kInstallsUpdates && !release.zip_url.empty() && !release.sha_url.empty();
  return answer;
}

// The Updates page, on the updater the set-up window has too (rl_updates.h).
// The page asks the network only when "Check now" is pressed. What a start asks by itself is
// rl_updates::AskAtStart.
shared::UpdatesHost UpdatesOf(const Host& host, GameMenu* menu) {
  shared::UpdatesHost page;
  page.version = host.overlay.version;
  page.service = "GitHub";
  page.check = [] {
    rl_updates::Ask();
    return [](shared::UpdateAnswer& answer) {
      const auto& release = rl_updates::Poll();
      if (!release) return false;
      answer = AnswerOf(*release);
      return true;
    };
  };
  page.quit_and_update = [menu, start = host.quit_and_update](std::string* why) {
    if (!menu->SaveNow(why)) return false;   // before the new program reads the file
    if (shared::ScriptedRun()) {
      REXLOG_WARN("menu: a scripted run: the Updates page is NOT started, and the game goes on");
      return true;
    }
    if (start && start()) return true;
    *why = "Not started: quit, then start it with --update.";
    return false;
  };
  page.quit_question = "Quit SEGA Rally Online Arcade and open the Updates page? It downloads and installs {tag} while "
                       "the game is closed.";
  page.quit_help = "Asks first. The game ends, and its Updates page downloads and installs {tag}.";
  page.by_hand = kUpdateByHand;
  if (!shared::SteamGamingMode()) {   // a browser would open behind the game there
    page.open_page = [](const std::string& url) {
      return pmenu::update::OpenInBrowser(rl_updates::Config(), url);
    };
  }
  page.pretend = shared::ScriptedRun();
  // The row "Check at every start" is the page's own; the getter is asked at every picture.
  page.check_at_start = &rl_settings::CheckAtStart;
  // Written at once, so a failure is told at once, in the words the menu has for its own settings
  // when it closes. (The library calls this from the menu's drawing: the lock is held.)
  page.set_check_at_start = [menu, ini = host.settings.file.path](bool on) {
    if (std::string why; !rl_settings::SetCheckAtStart(ini, on, &why)) menu->menu().notice("Settings not saved", why);
  };
  return page;
}

std::vector<Row> SettingRows(std::initializer_list<const char*> ids) {
  std::vector<Row> rows;
  for (const char* id : ids) rows.push_back(Row::setting(id));
  return rows;
}

void AddPages(pmenu::Menu& menu, GameMenu* owner, const Host& host) {
  // "Achievement unlocked", and what else names no place. The library's own, the bottom right,
  // is where a race has the speedometer; this is the one corner a race leaves empty.
  menu.notice_at = pmenu::NoticeAt::BottomLeft;
  menu.add_category("Display", [] {
    std::vector<Row> rows = SettingRows({"fullscreen", "window_size", "monitor", "vsync", "frame_rate",
                                         "internal_resolution", "antialiasing", "aspect_ratio",
                                         "hud_position"});
    // The graphics card could not do what the row "Antialiasing" asks for.
    shared::AddAntialiasingNow(rows, rl_plume::AntialiasingSteppedDownTo());
    // The tick is not always what the screen can do: off under gamescope, on where there
    // is no mailbox mode. (The renderer's list and the library's are the same five.)
    using Mine = rl_plume::VsyncGives;
    using Theirs = shared::VsyncGives;
    static_assert(int(Mine::kWhatItSays) == int(Theirs::WhatItSays));
    static_assert(int(Mine::kOffNoTearing) == int(Theirs::OffNoTearing));
    static_assert(int(Mine::kOffWaiting) == int(Theirs::OffWaiting));
    static_assert(int(Mine::kOnMayTear) == int(Theirs::OnMayTear));
    static_assert(int(Mine::kOnWaiting) == int(Theirs::OnWaiting));
    shared::AddVsyncNow(rows, static_cast<Theirs>(rl_plume::WhatVsyncGives()));
    return rows;
  });
  menu.add_category("Sound", [] { return SettingRows({"mute"}); });
  menu.add_category("Controls", [&menu, wheel = WheelRows(host.overlay.input, &menu)] {
    std::vector<Row> rows = SettingRows({"stick_dead_zone", "stick_speed", "key_ramp"});
    rows.push_back(Row::open_page(
        "Keyboard keys", [&menu] { return shared::MakeKeysPage(menu, "Keyboard keys", KeyRows()); }));
    rows.push_back(Row::open_page("Steering wheel", [&menu, wheel] {
      return shared::MakeWheelPage(menu, "Steering wheel", wheel);
    }));
    return rows;
  });
  const std::string& achievements = host.overlay.achievements_entry;
  menu.add_page(achievements, shared::MakeAchievementsPage(achievements, host.achievements));
  if (rl_updates::ByLauncher()) {
    menu.add_category("Updates", [version = host.overlay.version] {
      std::vector<Row> rows;
      rows.push_back(Row::text("This version", [version] { return "v" + version; }));
      rows.push_back(Row::text("Updates", [] { return std::string("Off: RecompLauncher does them"); }));
      rows.push_back(Row::text("Seen by", [] { return std::string("the variable RECOMPLAUNCHER=1"); }));
      rows.push_back(Row::text("Is that wrong?", [] { return std::string("Remove that variable, start again"); }));
      rows.push_back(Row::text("All versions", [] { return std::string("github.com/springah/rally_recomp"); }));
      for (Row& row : rows) {
        row.takes_cursor = true;
        row.help = "Not started by RecompLauncher? Then the variable RECOMPLAUNCHER was left set on this PC. Remove it "
                   "and start the game again: this page then checks for updates itself.";
      }
      return rows;
    });
  } else {
    menu.add_page("Updates", shared::MakeUpdatesPage(menu, "Updates", UpdatesOf(host, owner)));
  }
  menu.add_category("Debug", [owner, logs_dir = host.logs_dir, log_name = host.log_name] {
    std::vector<Row> rows =
        SettingRows({"texture_filtering", "console_colours", "menu_text_size", "key_hints", "log_level", "wheel_log",
                     "stick_log"});
    rows.push_back(owner->MarkLogRow());
    if (!shared::SteamGamingMode() && !logs_dir.empty()) {   // no file manager behind the game either
      rows.push_back(owner->LogFolderRow(log_name, [logs_dir] { return pmenu::update::OpenFolder(logs_dir); }));
    }
    rows.push_back(owner->ResetAllRow());
    // Only for who may wonder where his settings and saves are.
    if (const auto& folder = rl_data_folder::InUse(); folder.from == rl_data_folder::From::kVariable) {
      const std::string where = rex::path_to_utf8(folder.root);
      Row row = Row::text("Data folder", [where] { return where; });
      row.takes_cursor = true;
      row.help = where + ": settings, saves, logs. Named by the variable RECOMPLAUNCHER_DATA, which RecompLauncher "
                 "sets. If you do not use the launcher, remove that variable; the game then uses its own folder and "
                 "Documents again.";
      rows.push_back(std::move(row));
    }
    if (const std::string& old = rl_data_folder::OldSaves(); !old.empty()) {
      Row row = Row::text("Old saves", [] { return rl_data_folder::OldSavesPlace(); }, pmenu::Tone::Marker);
      row.takes_cursor = true;
      row.help = old;
      rows.push_back(std::move(row));
    }
    return rows;
  });
  menu.add_action("Quit", [quit = host.overlay.quit] { quit("the menu"); }, "Quit SEGA Rally?");   // asked on a page first
}

}  // namespace

std::unique_ptr<GameMenu> MakeGameMenu(Host host) {
  shared::SetScriptVariable("RL_MENU_SCRIPT");
  host.overlay.text_size = [] { return rl_settings::InForce().text_size; };
  auto menu = std::make_unique<GameMenu>(host.overlay);
  host.settings.set_fullscreen = menu->FullscreenApply();
  host.settings.set_window_size = menu->WindowSizeApply();
  host.settings.input = host.overlay.input;
  menu->SetUp(Settings(host.settings), host.settings.file,
              [&host, owner = menu.get()](pmenu::Menu& m) { AddPages(m, owner, host); });
  return menu;
}

}  // namespace rl_menu
