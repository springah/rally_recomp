// SEGA Rally Online Arcade (XBLA) - ReXGlue static recompilation
// Title ID: 58410AC2
//
// The game is drawn by the port's native renderer (src/rl_plume.cpp). The SDK's
// emulated GPU (--gpu_plugin=xenos), the reference the native renderer is checked
// against, is only in a developer's build (RALLY_EMULATED_GPU, CMakeLists.txt).

#include "rally_init.h"
#include "launcher/game_source.h"
#include "rl_achievements.h"
#include "rl_aspect.h"
#include "rl_commit.h"
#include "rl_data_folder.h"
#include "rl_game_files.h"
#include "rl_hud.h"
#include "rl_menu.h"
#include "rl_null_audio.h"
#include "rl_pause.h"
#include "rl_plume.h"
#include "rl_prepare.h"
#include "rl_settings.h"
#include "rl_frame_rate.h"
#ifdef RALLY_EMULATED_GPU
#include "rl_settings_rows.h"
#endif
#include "rl_start_hint.h"
#include "rl_stick.h"
#include "rl_timing_probe.h"
#include "rl_updates.h"
#include "rl_wheel.h"

#include <ports_menu/fonts.h>
#include <ports_menu/setup_pages.h>
#include <ports_menu_files/file_picker.h>
#include <ports_menu_files/self_update.h>
#include <ports_menu_rexglue/setup_dialog.h>

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/input/input_system.h>
#include <rex/logging.h>
#include <rex/process_exit.h>
#include <rex/logging/api.h>
#include <rex/platform/env.h>
#include <rex/rex_app.h>
#include <rex/runtime.h>
#include <rex/system.h>
#include <rex/system/kernel_state.h>
#include <rex/ui/imgui_drawer.h>
#include <rex/ui/immediate_drawer.h>
#include <rex/ui/keybinds.h>
#include <rex/ui/overlay/achievement_icon_cache.h>
#include <rex/ui/ui_event.h>
#include <rex/ui/virtual_key.h>
#include <rex/ui/window.h>
#include <rex/ui/window_listener.h>

#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_timer.h>
#include <SDL3/SDL_video.h>
#include <imgui.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// One folder for everything the game writes, for launchers that keep a game's
// data with it (RecompLauncher passes its {data} folder): rally.ini, cache/,
// logs/, the saves (saves/) and the game (game/). Empty, the default, changes
// nothing. As daytona_recomp's.
REXCVAR_DEFINE_STRING(data_root, "", "Rally",
                      "Keep settings, saves, cache and logs here, and play the game from its game/ folder");

// The setup step: `rally --prepare --game=<package> --data_root=<folder>`
// unpacks the player's XBLA package into <folder>/game and exits, with no
// window. See rl_prepare.h.
REXCVAR_DEFINE_BOOL(prepare, false, "Rally",
                    "Unpack --game into --data_root's game/ folder without a window, then exit");
REXCVAR_DEFINE_STRING(game, "", "Rally", "Your SEGA Rally Online Arcade XBLA package, for --prepare");

// The set-up window (the menu library's pages over src/launcher). It opens by itself
// when the game data root holds no default.xex; these are the other ways in.
REXCVAR_DEFINE_BOOL(rally_setup, false, "Rally", "Open the set-up window at start even when the game is installed");
REXCVAR_DEFINE_STRING(rally_setup_source, "", "Rally",
                      "Set up from this file or folder with no clicks (your package, a folder or an archive), "
                      "then play");
REXCVAR_DEFINE_BOOL(rally_setup_no_copy, false, "Rally",
                    "With --rally_setup_source: play the game from where it is instead of copying it");
// The updater (the menu library's; rl_updates.h).
REXCVAR_DEFINE_BOOL(update, false, "Rally",
                    "Open the set-up window on its Updates page and check GitHub for a newer release at once");

namespace {

// Where the game data root came from (RallyApp::OnConfigurePaths), for the set-up window.
enum class RootSource { kDefault, kExplicit, kIni };
RootSource g_root_source = RootSource::kDefault;
// rally.ini's [Storage] game_path when the folder it names is gone.
std::filesystem::path g_missing_game_path;

// The port's own folder for the game: game/ in the data folder, assets/ beside the
// executable without one. A game put into assets/ by hand is played from there
// also when only the launcher's variable names a data folder.
std::filesystem::path OwnGameFolder(const std::filesystem::path& exe_dir, const std::filesystem::path& data_root) {
  if (data_root.empty()) return exe_dir / "assets";
  if (rl_data_folder::InUse().from == rl_data_folder::From::kVariable &&
      !rally::launcher::GameInPlace(data_root / "game") && rally::launcher::GameInPlace(exe_dir / "assets")) {
    return exe_dir / "assets";
  }
  return data_root / "game";
}

// What goes after "game_path =": relative to the ini's folder when the game sits under it, else
// the full path. UTF-8, as rl_settings reads it back. (daytona_recomp's IniGamePathText.)
std::string IniGamePathText(const std::filesystem::path& base_dir, const std::filesystem::path& game) {
  const auto rel = game.lexically_relative(base_dir);
  std::filesystem::path shown = game;
  if (!rel.empty() && *rel.begin() != "..") shown = rel;
  shown.make_preferred();
  return rex::path_to_utf8(shown);
}

// The overlay's font: the menu library's own, in all its sizes. The menu and its
// notices pick theirs; the set-up window has the same one, by the same setting.
// (Empty under the emulated renderer, whose drawer is the SDK's.)
std::vector<ImFont*> g_overlay_fonts;

void AddOverlayFonts(ImFontAtlas* atlas) { g_overlay_fonts = pmenu::add_fonts(*atlas); }

ImFont* SetupWindowFont(const ImVec2& display) {
  return pmenu::pick_font(g_overlay_fonts.data(), int(g_overlay_fonts.size()), display,
                          pmenu::text_size_of(rl_settings::InForce().text_size));
}

// What an install came to, as the set-up window's pages take it.
pmenu::SetupResult ForThePages(rally::launcher::InstallResult from) {
  using From = rally::launcher::InstallResult;
  using To = pmenu::SetupResult;
  using Level = rally::launcher::Level;
  To to;
  switch (from.status) {
    case From::Status::kOk: to.kind = To::Kind::Ok; break;
    case From::Status::kNoGame: to.kind = To::Kind::NoGame; break;
    case From::Status::kNothing: to.kind = To::Kind::Nothing; break;
    case From::Status::kRefused: to.kind = To::Kind::Refused; break;
    case From::Status::kFailed: to.kind = To::Kind::Failed; break;
    case From::Status::kCancelled: to.kind = To::Kind::Cancelled; break;
  }
  to.headline = std::move(from.headline);
  for (auto& [level, text] : from.lines) {
    to.lines.emplace_back(level == Level::kInfo   ? pmenu::Tone::Normal
                          : level == Level::kOk   ? pmenu::Tone::Good
                          : level == Level::kWarn ? pmenu::Tone::Marker
                                                  : pmenu::Tone::Bad,
                          std::move(text));
  }
  if (to.kind == To::Kind::Ok) to.game_root = std::move(from.play_root);   // else "Play" stays where it was
  to.remember = from.remember == From::Remember::kSet     ? To::Remember::Set
                : from.remember == From::Remember::kClear ? To::Remember::Clear
                                                          : To::Remember::Keep;
  return to;
}

// The set-up window's "Play": why the game in `root` does not start, for its page, or nothing. The quick look of a
// start that has no window (rl_game_files::EndIfDamaged), here with the way out that this window has.
std::string WhyItDoesNotStart(const std::filesystem::path& root, const std::filesystem::path& seen_files) {
  const auto damage = rl_game_files::QuickLook(root, seen_files);
  if (!damage) return {};
  const bool program = damage->file == "default.xex";
  REXLOG_WARN("Launcher: the game does not start ({} {}); the window says so", damage->file, damage->wrong);
  std::string text = std::string("SEGA Rally Online Arcade does not start: ") +
                     (program ? "the game's program file " : "a file of the game ") + damage->wrong + ".\n\n" +
                     damage->file + "\nin " + rex::path_to_utf8(root) + "\n";
  if (damage->count > 1) text += "(and " + std::to_string(damage->count - 1) + " more: the log names them)\n";
  text += "\nAdd your game files again and install them. Game files that are replaced are kept (in a folder named "
          "game.before). Your settings and saves stay.";
  // (As in EndIfDamaged: then installing them again is no help.)
  if (program) {
    text += " If this window then says that your game files are another version, this program is not made for them.";
  }
  return text + "\n\nIf you changed this file yourself, or want to start all the same: start the game with "
                "RL_ANY_GAME_FILES=1 in the environment, at every start.";
}
}  // namespace

#define RALLY_STR2(x) #x
#define RALLY_STR(x) RALLY_STR2(x)

// The SDK's rex_app.cpp, which this port compiles itself, calls this in place of
// its ShowSimpleMessageBox (CMakeLists.txt): a launch that fails puts no box on
// the screen of an unattended run (RECOMP_NO_BOXES). It has logged the text
// already.
namespace rex {
void ShowOrLogMessageBox(SimpleMessageBoxType type, std::string_view message) {
  if (pmenu::update::BoxesOff()) {
    REXLOG_WARN("message box (not shown): {}", message);
    return;
  }
  ShowSimpleMessageBox(type, message);
}
}  // namespace rex

class RallyApp : public rex::ReXApp {
 public:
  using rex::ReXApp::ReXApp;

  ~RallyApp() override {
    checking_.Stop();   // first of all: both use what the app is made of
    setup_frames_.Stop();
    if (rex::ui::Window* w = window()) w->RemoveListener(&focus_watch_);
    // The renderer lets go of the overlay before its objects are destroyed
    // (each of these calls waits for a swap in progress).
    if (overlay_imgui_ != nullptr) {
      rl_plume::SetOverlayPreDraw(nullptr);
      rl_plume::SetOverlayPrepare(nullptr);
      rl_plume::SetImGuiDrawer(nullptr);
      rex::ui::UnregisterBind("bind_achievements");
      rl_achievements::Detach();
      settings_menu_.reset();   // after the game's Achievements entry stopped asking it
    }
  }

  static std::unique_ptr<rex::ui::WindowedApp> Create(rex::ui::WindowedAppContext& ctx) {
    // (Before this, before wWinMain even: rl_exe_path.cpp ends a start from a path that
    // is too long for the graphics driver.)
    // First of all, whatever this start is for: an update that an earlier run
    // did not finish.
    rl_updates::FinishUpdate(REXCVAR_GET(prepare));
    // --prepare runs here, before any window or runtime exists, and never
    // returns. (daytona_recomp's, as are the words it prints.)
    if (REXCVAR_GET(prepare)) {
      const std::filesystem::path data_root = rl_data_folder::InUse().root;
      const int code = rl_prepare::Run(rex::to_path(REXCVAR_GET(game)), data_root);
      if (code == 0) rl_settings::WriteNewFile(data_root / "rally.ini");
      rex::FlushAndEndProcess(code);
    }
    return std::unique_ptr<RallyApp>(new RallyApp(ctx, "rally", PPCImageConfig));
  }

 protected:
  // The log is open, and nothing has been written to it yet.
  void OnPostInitLogging() override { rl_data_folder::HideProfileInLog(); }

  void OnConfigurePaths(rex::PathConfig& paths) override {
    const std::filesystem::path exe_dir = rex::filesystem::GetExecutableFolder();
    // --data_root moves rally.ini, cache/, logs/, the saves (saves/) and the
    // game (game/) from beside the executable into that folder. Explicit
    // --game_data_root, --user_data_root and --log_file still win. Without it,
    // nothing here changes.
    const std::filesystem::path data_root = rl_data_folder::InUse().root;
    const std::filesystem::path base_dir = data_root.empty() ? exe_dir : data_root;
    const std::filesystem::path usual_saves = paths.user_data_root;
    rl_data_folder::EndIfNotWritable(exe_dir);
    if (!data_root.empty()) {
      if (rex::cvar::GetFlagByName("user_data_root").empty()) paths.user_data_root = data_root / "saves";
      rl_settings::KeepLogsIn(data_root / "logs");
    }
    const bool explicit_root = !paths.game_data_root.empty();
    // The whole picture shown, not the SDK's cropped safe area. A default
    // only: the command line and the settings file still win.
    rex::cvar::SetDefault("present_safe_area_x", "100");
    rex::cvar::SetDefault("present_safe_area_y", "100");
    // The game writes the loading movie's frames past the end of their buffer:
    // the movie is coded 720x544 and its buffers hold 540 rows of 768 pixels
    // (0x195000 bytes of physical memory), so four rows, 0x3000 bytes, land
    // after it. On a console nothing that matters follows the buffer; here the
    // next block up was XAudio2's XMA playback pool, and the audio thread
    // crashed on the overwritten playback about 170 s into the attract loop, at
    // the second loading screen. Unused room after every large physical
    // allocation takes the overrun: measured, two pages still crash and three
    // do not; 64 KB is the margin. (An SDK without this setting ignores the
    // call. A command-line value of 0 does not turn it off, because 0 is the
    // SDK's own default: pass 1 for a single page.)
    rex::cvar::SetDefault("physical_alloc_slack", "65536");
    // The game data root defaults to an "assets" folder beside the executable,
    // so a packaged copy runs on a plain double-click, as the sibling ports do.
    // An explicit --game_data_root still wins (a build-folder run passes
    // --game_data_root=extracted).
    //
    // rally.ini beside the executable (made at the first run): the window's
    // size and mode, vsync, the folders, the log. Its [Storage] game_path
    // comes between the two: the folder the set-up window's "Play from where
    // it is" chose, if it is still there. One that is gone is kept for the
    // set-up window to say so.
    rl_settings::ConfigurePaths(base_dir, paths);
    rl_data_folder::LookForOldSaves(usual_saves, paths.user_data_root);
    if (explicit_root) {
      g_root_source = RootSource::kExplicit;
    } else if (!paths.game_data_root.empty()) {
      g_root_source = RootSource::kIni;
    } else if (!rl_settings::IniGamePath().empty()) {
      g_missing_game_path = rl_settings::IniGamePath();
    }
    if (paths.game_data_root.empty()) {
      paths.game_data_root = OwnGameFolder(exe_dir, data_root);
    }
    // The translated shaders go in the cache folder, not beside the executable,
    // whose folder may not be writable.
    rl_plume::SetShaderFileFolder(paths.cache_root);
    config_path_copy_ = paths.config_path;
    // rally.ini has been read. Asked this early, the answer is mostly there when the
    // start gets to OnFinalizePaths.
    rl_updates::AskAtStart(REXCVAR_GET(update) || !REXCVAR_GET(rally_setup_source).empty());
  }

  // UI thread; the window exists, the game has not started. Whether the set-up
  // window comes up is decided here. It opens when:
  //   a) the game data root holds no default.xex (a fresh copy of the port),
  //   b) --rally_setup,
  //   c) --rally_setup_source=<path> (scripted: installs from that path with no
  //      clicks, then plays),
  //   d) the folder rally.ini's game_path names is gone,
  //   e) --update: it opens on its Updates page and checks for a newer release at once,
  //   f) Windows: the check that this start made by itself has found a newer release that
  //      can be installed and was not skipped. It opens on the question; "Not now" goes
  //      on into the game. The start waits for the answer, 3 seconds at the most.
  // Anything else goes straight into the game, as before.
  std::optional<rex::PathConfig> OnFinalizePaths(const rex::PathConfig& defaults,
                                                 std::function<void(rex::PathConfig)> resume) override {
    namespace launcher = rally::launcher;
    REXLOG_WARN("{}", rl_data_folder::LogLine(defaults.user_data_root));
    if (!rl_data_folder::OldSaves().empty()) REXLOG_WARN("data folder: {}", rl_data_folder::OldSaves());
    rl_updates::LogNotes();
    StartQuitTest();
    if (rl_updates::ByLauncher()) REXLOG_WARN("update: off. {}", rl_updates::kByLauncher);
    const bool asked = REXCVAR_GET(rally_setup) || UpdateAsked();
    const bool have_game = g_missing_game_path.empty() && launcher::GameInPlace(defaults.game_data_root);
    const std::filesystem::path install_dir = InstallFolder(defaults);
    // What a set-up that was closed in the middle of opening an archive left
    // beside it. (Not beside a folder named with --game_data_root: that one is
    // the player's.)
    if (const int gone = g_root_source == RootSource::kExplicit ? 0 : launcher::RemoveInstallLeftovers(install_dir);
        gone > 0) {
      REXLOG_WARN("Launcher: removed {} folder(s) an interrupted set-up left beside {}", gone,
                  rex::path_to_utf8(install_dir));
    }
    const bool straight_in = have_game && !asked && REXCVAR_GET(rally_setup_source).empty();
    if (straight_in) {
      rl_game_files::EndIfDamaged(defaults.game_data_root, SeenFiles(defaults));
#ifdef _WIN32
      using Found = pmenu::update::StartCheck::Found;
      const Found found = rl_updates::AtStart().Look();
      if (found == Found::kWaiting) {
        WaitForStartCheck(defaults, std::move(resume));
        return std::nullopt;
      }
      if (found != Found::kNewer) return defaults;
#else
      return defaults;   // nothing is installed here, so nothing waits: TellOfNewVersion
#endif
    }
    if (OpenSetupWindow(defaults, std::move(resume), straight_in)) return std::nullopt;
    return defaults;
  }

 private:
  // --update, unless a launcher does the updates.
  static bool UpdateAsked() { return REXCVAR_GET(update) && !rl_updates::ByLauncher(); }

  // The list of the game's files that were read and found whole (rl_game_files.h).
  static std::filesystem::path SeenFiles(const rex::PathConfig& paths) { return paths.cache_root / "rally_game_files.txt"; }

  // Install puts the game in the port's own folder: the game data root, unless
  // that is a folder the player chose to play from (never written to).
  static std::filesystem::path InstallFolder(const rex::PathConfig& paths) {
    if (g_root_source != RootSource::kIni) return paths.game_data_root;
    return OwnGameFolder(rex::filesystem::GetExecutableFolder(), rl_data_folder::InUse().root);
  }

  // The game could start, and the answer to this start's check is not there yet. The UI
  // thread is not held up meanwhile: the window moves and can be closed. After half a second
  // it says "Checking for updates..." (the menu library's notice, in the native renderer's
  // frames without the game, as the set-up window has them).
  void WaitForStartCheck(const rex::PathConfig& defaults, std::function<void(rex::PathConfig)> resume) {
    // (Until now it has the SDK's own title, and the game's comes with the game.)
    if (rex::ui::Window* w = window()) w->SetTitle("SEGA Rally Online Arcade v" RALLY_STR(RALLY_VERSION));
    using Found = pmenu::update::StartCheck::Found;
    const bool own_frames = imgui_drawer() == nullptr && rl_plume::Enabled() && window() != nullptr;
    if (own_frames) {
      rl_plume::SetHostWindow(window()->GetNativeWindowHandle());
      EnsureOverlayStack();
    }
    pmenu::rexglue::CheckingOptions options;
    options.text_size = pmenu::text_size_of(rl_settings::InForce().text_size);
    options.pick_font = [](ImVec2 display) { return SetupWindowFont(display); };
    checking_.Start(
        app_context(), overlay_imgui_.get(), [] { return rl_updates::AtStart().Look() == Found::kWaiting; },
        // (With the emulated renderer nothing is shown, and it only waits.)
        [this, own_frames] {
          if (!own_frames) return false;
          TellScreen();
          return rl_plume::PresentOverlayOnly();
        },
        [this, defaults, resume = std::move(resume)] {
          if (rl_updates::AtStart().Look() == Found::kNewer && OpenSetupWindow(defaults, resume, true)) return;
          // Not from inside the tick: this starts the whole game.
          app_context().CallInUIThreadDeferred([resume, defaults] { resume(defaults); });
        },
        std::move(options));
  }

  // The set-up window. Its pages are the menu library's (ports_menu/setup_pages.h), the
  // install behind them is src/launcher's. `for_update`: only to ask about a newer
  // version, in front of a game that could start. False: there is nothing to draw it
  // with, and `resume` has not been used.
  bool OpenSetupWindow(const rex::PathConfig& defaults, std::function<void(rex::PathConfig)> resume, bool for_update) {
    namespace launcher = rally::launcher;
    const std::filesystem::path exe_dir = rex::filesystem::GetExecutableFolder();
    const std::filesystem::path data_root = rl_data_folder::InUse().root;
    const std::filesystem::path base_dir = data_root.empty() ? exe_dir : data_root;
    const std::string auto_source = REXCVAR_GET(rally_setup_source);
    const bool update_asked = UpdateAsked();
    const bool asked = REXCVAR_GET(rally_setup) || update_asked;
    const bool game_missing = !g_missing_game_path.empty();
    const std::filesystem::path install_dir = InstallFolder(defaults);
    const std::filesystem::path seen_files = SeenFiles(defaults);

    // Who draws it. With the emulated renderer the SDK has a drawer and a
    // presenter that repaints by itself. Under the native renderer the app owns
    // the overlay and nothing presents before the game runs, so this app shows
    // the frames itself (setup_frames_).
    rex::ui::ImGuiDrawer* drawer = imgui_drawer();
    const bool own_frames = drawer == nullptr && rl_plume::Enabled();
    if (own_frames && window() != nullptr) {
      rl_plume::SetHostWindow(window()->GetNativeWindowHandle());
      EnsureOverlayStack();
      drawer = overlay_imgui_.get();
    }
    // (RL_UPDATE_BOXES=1, with RECOMP_NO_BOXES: a test of the message-box route, as
    // if there were no set-up window.)
    if (update_asked && pmenu::update::BoxesOff() && std::getenv("RL_UPDATE_BOXES") != nullptr) {
      rl_updates::RunMessageBoxes();
    }
    if (drawer == nullptr) {
      if (update_asked) rl_updates::RunMessageBoxes();
      REXLOG_WARN("Launcher: no overlay drawer, so no set-up window; {}",
                  for_update ? "the game starts without the question about the newer version"
                             : "the missing game data is reported the old way");
      return false;
    }

    pmenu::SetupHost host;
    host.title = "SEGA Rally Online Arcade (recompiled) v" RALLY_STR(RALLY_VERSION);
    host.name = "SEGA Rally Online Arcade";
    host.platform = "Xbox 360, Xbox Live Arcade";
    host.version = RALLY_STR(RALLY_VERSION);
    host.size = "about 1.3 GB";
    host.program = rl_updates::Config().exe_name;
    host.settings = "rally.ini";
    host.pick_font = &SetupWindowFont;
    host.reason = for_update                      ? pmenu::SetupReason::Update
                  : !auto_source.empty() || asked ? pmenu::SetupReason::Asked
                  : game_missing                  ? pmenu::SetupReason::GameMissing
                                                  : pmenu::SetupReason::NoGame;
    host.missing_path = g_missing_game_path;
    host.warning = rl_data_folder::OldSaves();
    host.game_root = defaults.game_data_root;
    host.install_root = install_dir;
    host.game_in_place = g_root_source == RootSource::kIni;

    const launcher::GamedataScan gamedata = launcher::ScanGamedata(base_dir);
    host.drop_folder = gamedata.dir;
    if (!gamedata.files.empty()) {
      host.sources.push_back({gamedata.dir,
                              "gamedata\\  (" + std::to_string(gamedata.files.size()) + " file(s), " +
                                  launcher::FormatBytes(gamedata.bytes) + ")",
                              true});
    }
    host.drop_folder_seen = [base_dir, gamedata] {
      if (launcher::WriteGamedataStamp(base_dir, gamedata)) REXLOG_WARN("Launcher: gamedata recorded as processed");
    };

    // The file dialogs and the archive reader (Windows' own tar.exe) exist on Windows only; on the other systems
    // the window offers what works there: a typed path and the gamedata folder.
#ifdef _WIN32
    const auto picker = std::make_shared<pmenu::files::FilePicker>();
    host.choose = [this, picker](bool folder, const std::string& title) {
      picker->Open(window() != nullptr ? window()->GetNativeWindowHandle() : nullptr, folder, title);
    };
    host.chosen = [picker](std::filesystem::path& chosen, std::string& error) {
      switch (picker->Poll(chosen, error)) {
        case pmenu::files::PickState::kPending: return pmenu::SetupChoice::Waiting;
        case pmenu::files::PickState::kPicked: return pmenu::SetupChoice::Chosen;
        case pmenu::files::PickState::kFailed: return pmenu::SetupChoice::Failed;
        default: return pmenu::SetupChoice::Closed;
      }
    };
#else
    host.opens_archives = false;
#endif

    launcher::InstallOptions install;
    install.exe_dir = exe_dir;
    install.assets_dir = install_dir;
    install.current_root = defaults.game_data_root;
    install.images.push_back({"SEGA Rally Online Arcade (Xbox Live Arcade)", rl_game_files::kGameSha1});
    host.play_in_place = [images = install.images](const std::vector<std::filesystem::path>& sources) {
      const launcher::InPlaceGame game = launcher::FindInPlaceGame(sources, images);
      return game.available ? game.path : std::filesystem::path();
    };
    // (The worker thread. It reads the whole game, 1.3 GB, before it takes it: with a bar and "Cancel".)
    host.install = [install = std::move(install)](const std::vector<std::filesystem::path>& sources, bool no_copy,
                                                  pmenu::SetupProgress& page) {
      launcher::InstallOptions options = install;
      options.sources = sources;
      options.no_copy = no_copy;
      launcher::Progress progress(page);
      return ForThePages(launcher::RunInstall(options, progress));
    };
    host.has_game = &launcher::GameInPlace;
    // (host.whole stays empty: it would be asked each time the window gets the focus, and reading takes too long for
    // that. "Play" asks why_not.)
    host.why_not = [seen_files](const std::filesystem::path& game) { return WhyItDoesNotStart(game, seen_files); };

    host.updates = rl_updates::ForSetupWindow([ini = config_path_copy_](const std::string& tag) {
      rl_settings::InForce().skip_version = tag;
      const bool saved = rl_settings::SaveKey(ini, "Updates", "skip_version", tag);
      REXLOG_WARN("rally.ini: skip_version = {}{}", tag, saved ? "" : " could not be saved");
    });
    host.open_updates = update_asked;
    host.auto_source = rex::to_path(auto_source);
    host.auto_no_copy = REXCVAR_GET(rally_setup_no_copy);
    // RL_SETUP_STAY=1: the scripted route stays on the result page after it worked too, so that the page can be
    // looked at (a test switch; Play then starts the game as it does after a set-up by hand).
    host.stay_on_result = std::getenv("RL_SETUP_STAY") != nullptr;
    host.log = [](const std::string& line) { REXLOG_WARN("Launcher: {}", line); };
    // RL_SETUP_INPUT_LOG=1: what the window saw of the mouse, for "I clicked and nothing happened" reports.
    host.log_input = std::getenv("RL_SETUP_INPUT_LOG") != nullptr;
    host.test_press = &rl_updates::TestPresses;
    REXLOG_WARN("Launcher: set-up window opens ({}; game data root {}; gamedata has {} file(s); drawn by {})",
                for_update             ? "a newer version is out"
                : !auto_source.empty() ? "scripted source"
                : game_missing         ? "the folder in rally.ini game_path is gone"
                : update_asked         ? "--update"
                : asked                ? "asked for"
                                       : "no default.xex",
                rex::path_to_utf8(defaults.game_data_root), gamedata.files.size(),
                own_frames ? "the native renderer" : "the SDK's presenter");
    host.quit = [this] { RequestQuit("set-up window"); };
    host.remember_game = [ini = config_path_copy_, base_dir](const std::filesystem::path& game) {
      std::string text = game.empty() ? std::string() : IniGamePathText(base_dir, game);
      if (text.find_first_of("#;") != std::string::npos) {
        REXLOG_WARN("Launcher: '{}' has a # or ; in it, which rally.ini cannot hold; it is played now but not "
                    "remembered",
                    text);
        text.clear();
      }
      if (rl_settings::SaveKey(ini, "Storage", "game_path", text)) {
        REXLOG_WARN("Launcher: rally.ini game_path = {}", text.empty() ? "(empty: the port's own folder)" : text);
      } else {
        REXLOG_WARN("Launcher: rally.ini could not be updated");
      }
    };
    // Play hands the paths to the SDK. Deferred, so the runtime is constructed
    // outside the ImGui frame that pressed the button; the game starts in this
    // same process.
    host.play = [this, resume = std::move(resume), defaults, seen_files,
                 own_frames](const std::filesystem::path& game_root) {
      const bool from_window = !game_root.empty();
      REXLOG_WARN("Launcher: Play; starting the game from {}",
                  rex::path_to_utf8(from_window ? game_root : defaults.game_data_root));
      rex::PathConfig paths = defaults;
      if (from_window) paths.game_data_root = game_root;
      app_context().CallInUIThreadDeferred([this, resume, paths, seen_files, own_frames, from_window] {
        // One more frame, now with no dialog on it: the window is cleared while
        // the game loads, instead of showing the set-up window's last frame.
        if (own_frames) rl_plume::PresentOverlayOnly();
        setup_frames_.Stop();
        // The window's own "Play" has looked a moment ago (why_not).
        if (!from_window) rl_game_files::EndIfDamaged(paths.game_data_root, seen_files);
        resume(paths);
      });
    };
    if (rex::ui::Window* w = window()) {
      w->SetTitle("SEGA Rally Online Arcade v" RALLY_STR(RALLY_VERSION) " - set-up");
    }
    if (own_frames) {
      setup_frames_.Start(
          app_context(), drawer, std::move(host),
          [this] {
            TellScreen();   // the pre-draw hook is not there yet
            return rl_plume::PresentOverlayOnly();
          },
          // No frame for five seconds: a window that has no size, or no graphics at all. It starts
          // the old way, where the SDK says what is missing.
          [update_asked](pmenu::SetupHost&& given_back) {
            if (update_asked) rl_updates::RunMessageBoxes();
            given_back.play({});
          });
    } else {
      new pmenu::rexglue::SetupDialog(drawer, std::move(host));   // (the drawer's own)
    }
    return true;
  }

 protected:
  // The set-up window's pages while it is up. Asked for each time, never kept.
  static pmenu::SetupPages* SetupWindowPages() {
    auto* const dialog = pmenu::rexglue::SetupDialog::Current();
    return dialog != nullptr ? &dialog->pages() : nullptr;
  }

  // A file dropped on the window goes into the set-up window's list (one file per event).
  void OnFileDrop(rex::ui::FileDropEvent& e) override {
    if (pmenu::SetupPages* const pages = SetupWindowPages()) {
      REXLOG_WARN("Launcher: file dropped: {}", rex::path_to_utf8(e.filename()));
      pages->add_source(e.filename());
    }
  }

  // The player may have put the game right meanwhile: "Play" comes back, and looks again when it is
  // pressed.
  void OnWindowFocusChanged(bool focused) override {
    if (!focused) return;
    if (pmenu::SetupPages* const pages = SetupWindowPages()) pages->look_again();
  }

  // "Save to config" of the SDK's own settings screen (emulated renderer only):
  // back into rally.ini, each setting in its own section. Here in every build: the
  // SDK's own version of this would write its plain list over the player's file.
  bool OnSaveSettings() override { return rl_settings::Save(config_path_copy_); }

  // The window's close button or Alt+F4 with the settings menu open: its changes
  // are kept, as when it closes. (RequestClose does not come by here.)
  bool OnWindowCloseRequested() override {
    if (settings_menu_) settings_menu_->SaveNow();
    return MayEnd();
  }

  // The overlay under the native renderer. Its GPU plugin (plume) declines
  // presentation, so the SDK makes neither an ImGui drawer nor its settings
  // screen: the app owns the drawer, as in daytona_recomp, rl_plume draws it, and
  // the settings menu on it is rl_menu.h's. (Under the emulated renderer the SDK
  // has its own overlay and settings screen, and none of this is used.)
  void OnPostSetup() override {
    rl_settings::OnPostSetup();
    if (rex::ui::Window* w = window()) {   // a wheel's force needs the window in front (rl_wheel.h)
      w->AddListener(&focus_watch_);
      rl_wheel::SetFocused(w->HasFocus());
    }
    // The sound is held while the game is paused (rl_pause.h; only a test switch pauses it so far).
    if (rex::Runtime* rt = runtime()) {
      rl_pause::SetAudioSystem(static_cast<rex::audio::AudioSystem*>(rt->audio_system()));
    }
    if (!rl_plume::Enabled() || imgui_drawer() != nullptr || window() == nullptr) {
#ifdef RALLY_EMULATED_GPU
      rl_settings::InstallOverlayRows();
      StartClickTest();
#endif
      StartKeyTest();
      return;
    }
    EnsureOverlayStack();   // made already when the set-up window was shown
    fullscreen_saved_ = rex::cvar::GetFlagByName("fullscreen");

    // While the settings menu is open every device is the menu's. (What a test
    // script presses after the SDK is held back in rl_pause's FilterPad.)
    if (rex::input::InputSystem* input = Input()) {
      input->SetGamepadsClaimedCallback(&rl_menu::InputClaimed);
      input->SetKeyboardClaimedCallback(&rl_menu::InputClaimed);
      // Start+Back is the menu's: the game must not pause or go back for a Start or
      // a Back that turns out to be half of it. The SDK holds the two back for this
      // long; a lone Start or Back reaches the game that much later.
      input->ReserveChord(rex::input::X_INPUT_GAMEPAD_START | rex::input::X_INPUT_GAMEPAD_BACK,
                          std::chrono::milliseconds(58));
    }
    // The key only counts a request (this runs on the window's thread).
    rex::ui::RegisterBind("bind_achievements", "F7", "Toggle achievements",
                          [this] { achievements_key_requests_.fetch_add(1); });
    MakeSettingsMenu();
    if (rex::Runtime* rt = runtime()) {
      rl_achievements::Attach(rt->kernel_state(), [this](std::function<void()> on_closed) {
        return settings_menu_->ShowAchievementsForGame(std::move(on_closed));
      });
    }
    StartKeyTest();
    rl_plume::SetOverlayPrepare([this] { settings_menu_->PrepareOverlay(); });
    rl_plume::SetOverlayPreDraw([this] {
      const rl_timing::HookTime timed;
      // RL_TEST_SCALE=<swap>:<scale>: that internal resolution from that swap
      // on, as the settings row would set it, for a check of a change mid-run.
      static const std::pair<uint64_t, int> scale_test = [] {
        const char* p = std::getenv("RL_TEST_SCALE");
        unsigned long long at = 0;
        int scale = 0;
        if (p == nullptr || std::sscanf(p, "%llu:%d", &at, &scale) != 2) return std::pair<uint64_t, int>(0, 0);
        return std::pair<uint64_t, int>(at, scale);
      }();
      static uint64_t scale_swaps = 0;
      if (scale_test.first != 0 && ++scale_swaps == scale_test.first) {
        rl_settings::PickInternalResolution(scale_test.second);
      }
      // RL_TEST_ASPECT=<swap>:<shape>[,<swap>:<shape>...]: that picture shape
      // from that swap on, as the settings row would set it (21:9, 4:3, auto ...).
      static const std::vector<std::pair<uint64_t, std::string>> aspect_test = [] {
        std::vector<std::pair<uint64_t, std::string>> steps;
        const char* p = std::getenv("RL_TEST_ASPECT");
        std::string text = p != nullptr ? p : "";
        for (size_t at = 0; at < text.size();) {
          const size_t comma = std::min(text.find(',', at), text.size());
          const std::string item = text.substr(at, comma - at);
          const size_t colon = item.find(':');
          if (colon != std::string::npos) {
            steps.emplace_back(std::strtoull(item.substr(0, colon).c_str(), nullptr, 10), item.substr(colon + 1));
          }
          at = comma + 1;
        }
        return steps;
      }();
      static uint64_t aspect_swaps = 0;
      ++aspect_swaps;
      for (const auto& [at, shape] : aspect_test) {
        if (at == aspect_swaps && !rl_aspect::Pick(shape)) REXLOG_WARN("rally: RL_TEST_ASPECT {} not understood", shape);
      }
      // RL_TEST_FULLSCREEN=<swap>:<1|0>[,<swap>:<1|0>...]: into fullscreen or
      // back to a window at those swaps, as F11 would.
      static uint64_t fullscreen_swaps = 0;
      ++fullscreen_swaps;
      static const std::vector<std::pair<uint64_t, bool>> fullscreen_test = [] {
        std::vector<std::pair<uint64_t, bool>> steps;
        for (const char* p = std::getenv("RL_TEST_FULLSCREEN"); p != nullptr && *p != '\0';) {
          char* end = nullptr;
          const uint64_t at = std::strtoull(p, &end, 10);
          if (end == p || *end != ':') break;
          steps.emplace_back(at, end[1] == '1');
          p = std::strchr(end, ',');
          if (p != nullptr) ++p;
        }
        return steps;
      }();
      for (const auto& [at, full] : fullscreen_test) {
        if (at != fullscreen_swaps) continue;
        REXLOG_WARN("rally: RL_TEST_FULLSCREEN: fullscreen = {}", full);
        app_context().CallInUIThread([this, full = full] {
          if (rex::ui::Window* w = window()) w->SetFullscreen(full);
          rex::cvar::SetFlagByName("fullscreen", full ? "true" : "false");
        });
      }
      RememberFullscreen();
      TellScreen();
      rl_hud::RunTest();
      rl_start_hint::Show(*settings_menu_, rl_settings::WarningCount(),
                          rl_data_folder::WithoutProfile(rl_data_folder::OldSavesPlace()));
      if (auto unlocked = rl_achievements::TakeUnlocked(); !unlocked.empty()) {
        settings_menu_->ShowUnlocked(std::move(unlocked));
      }
      rl_updates::RunTest([this] { RequestQuit("quit and update"); });
      TellOfNewVersion();
      ShowShaderCount();
      if ((achievements_key_requests_.exchange(0) & 1) != 0) settings_menu_->ToggleAchievements();
      settings_menu_->Frame();   // reads its key and the pads, opens and closes
    });
  }

  void OnPreSetup(rex::RuntimeConfig& config) override {
    // Since the SDK's GPU-plugin split an empty gpu_plugin means "no GPU":
    // the native renderer unless the command line named one, as in daytona_recomp.
    if (config.gpu_plugin.empty()) {
      config.gpu_plugin = "plume";
    }
#ifndef RALLY_EMULATED_GPU
    // An old shortcut may still ask for the emulated renderer. The SDK would refuse to
    // start; the game can be played all the same, so it is, and the log says how.
    if (config.gpu_plugin == "xenos") {
      REXLOG_WARN("--gpu_plugin=xenos: the emulated renderer is not in this build. The game is drawn by its native "
                  "renderer, as without --gpu_plugin=xenos, which can be left out");
      config.gpu_plugin = "plume";
    }
#endif
    // plume: the native renderer. That plugin keeps the game running and draws
    // nothing; src/rl_plume.cpp draws.
    rl_plume::SetEnabled(config.gpu_plugin == "plume");
#ifdef RALLY_EMULATED_GPU
    if (config.gpu_plugin == "xenos") {
      // (scripts/stage_release.ps1 knows a build with the emulated renderer by this line.)
      REXLOG_WARN("--gpu_plugin=xenos: drawn by the emulated renderer, not the native one");
      rl_settings::TellEmulatedRenderer();
      // The game leaves texture fetch constants of the "invalid" type bound
      // (about 70 warnings a second on the attract screen); the emulated GPU
      // refuses such a draw unless told otherwise. Same setting as daytona_recomp.
      rex::cvar::SetFlagByName("gpu_allow_invalid_fetch_constants", "true");
    }
#endif
    // Sound: the SDK's SDL back end, but silent instead of dead when no
    // playback device opens (rl_null_audio.h says why the game would end).
    // RL_NOAUDIO=1 never opens a device: for unattended runs.
    if (std::getenv("RL_NOAUDIO") != nullptr) {
      config.audio_factory = REX_AUDIO_BACKEND(rl_null_audio::NullAudioSystem);
      REXLOG_WARN("RL_NOAUDIO set: the silent audio back end, there will be no sound");
    } else {
      config.audio_factory = REX_AUDIO_BACKEND(rl_null_audio::ResilientAudioSystem);
    }
    REXLOG_WARN("{}", RallyCommitStamp());
    rl_settings::LogWarnings();   // what rally.ini said that was not understood
    rl_stick::Start();
    rl_settings::RemoveOldLogs();   // this run's own is open by now and counts as the newest
  }

  void OnPreLaunchModule() override {
    if (auto* wnd = window()) {
      wnd->SetTitle("SEGA Rally Online Arcade v" RALLY_STR(RALLY_VERSION));
      // One window: the native renderer presents into this one.
      if (rl_plume::Enabled()) rl_plume::SetHostWindow(wnd->GetNativeWindowHandle());
      rl_frame_rate::ReadDisplayRate(wnd->GetNativeWindowHandle());
      // The screen the first swap chain is made for: a move after this is one.
      TellRendererTheScreen();
    }
  }

 private:
  // A minimised window has lost the focus too.
  struct FocusWatch final : rex::ui::WindowListener {
    void OnGotFocus(rex::ui::UISetupEvent&) override { rl_wheel::SetFocused(true); }
    void OnLostFocus(rex::ui::UISetupEvent&) override { rl_wheel::SetFocused(false); }
  };
  FocusWatch focus_watch_;

  // The app-owned overlay stack of the native renderer (see OnPostSetup): its
  // own ImGuiDrawer on the renderer's ImmediateDrawer. Made once, by whichever
  // needs it first: the set-up window or the game's start.
  void EnsureOverlayStack() {
    if (overlay_imgui_ != nullptr || imgui_drawer() != nullptr || window() == nullptr) return;
    overlay_immediate_ = rl_plume::CreateImmediateDrawer();
    overlay_imgui_ = std::make_unique<rex::ui::ImGuiDrawer>(window(), 64, &AddOverlayFonts);
    overlay_imgui_->SetImmediateDrawer(overlay_immediate_.get());
    rl_plume::SetImGuiDrawer(overlay_imgui_.get());
  }

  rex::input::InputSystem* Input() {
    rex::Runtime* rt = runtime();
    return rt != nullptr ? static_cast<rex::input::InputSystem*>(rt->input_system()) : nullptr;
  }

  // From OnPostSetup, once every setting has its value.
  void MakeSettingsMenu() {
    rl_menu::Host host;
    host.settings.file.path = config_path_copy_;
    host.settings.file.name = "rally.ini";
    host.settings.file.top_note = rl_settings::FlatMarker();
    host.settings.file.replace = &rl_settings::ReplaceTextFile;
    host.settings.monitors = rl_frame_rate::MonitorCount();
    host.overlay.window = window();
    host.overlay.drawer = overlay_imgui_.get();
    host.overlay.input = [this] { return Input(); };
    host.overlay.fonts = g_overlay_fonts;
    host.overlay.later = [this](std::function<void()> fn) { app_context().CallInUIThreadDeferred(std::move(fn)); };
    host.overlay.between_draws = &rl_plume::TryBetweenDraws;
    host.overlay.window_pixels = &rl_plume::WindowPixels;
    host.overlay.quit = [this](const char* source) { RequestQuit(source); };
    // (Not from inside a present: resizing the surface there crashes the driver.)
    host.overlay.set_fullscreen = [this](bool on) {
      app_context().CallInUIThreadDeferred([this, on] {
        if (rex::ui::Window* w = window()) w->SetFullscreen(on);
      });
    };
    host.overlay.version = RALLY_STR(RALLY_VERSION);
    host.achievements = [this]() -> rex::system::AchievementManager* {
      rex::Runtime* rt = runtime();
      rex::system::KernelState* kernel = rt != nullptr ? rt->kernel_state() : nullptr;
      return kernel != nullptr ? &kernel->achievements() : nullptr;
    };
    // Each achievement's picture, for its notice and its row in the list, out of the
    // player's own game files. The menu asks for them only from PrepareOverlay, outside
    // the overlay's pass: a texture must never be made while that records.
    achievement_icons_ = std::make_unique<rex::ui::AchievementIconCache>(overlay_immediate_.get(), runtime());
    host.overlay.achievement_icon = [this](const rex::system::AchievementInfo& achievement) {
      rex::ui::ImmediateTexture* const icon = achievement_icons_->GetIcon(achievement);
      return icon != nullptr ? reinterpret_cast<ImTextureID>(icon) : ImTextureID_Invalid;
    };
    host.quit_and_update = [this] {
      if (!rl_updates::QuitAndUpdate()) return false;
      RequestQuit("the menu: quit and update");
      return true;
    };
    if (const std::filesystem::path log = rl_settings::ThisRunsLog(); !log.empty()) {
      host.logs_dir = log.parent_path();
      host.log_name = rex::path_to_utf8(log.filename());
    }
    settings_menu_ = rl_menu::MakeGameMenu(std::move(host));
  }

  // RL_KEY_TEST="50:F7 54:F11:2000": that many seconds from here, hands the app a
  // key the way the window delivers it, on the UI thread (held for those
  // milliseconds, with the keyboard's repeats): first to the settings menu, which
  // stands in front of the key binds, then to the binds. Nothing is sent to any
  // window. (daytona_recomp's DT_KEY_TEST.)
  void StartKeyTest() {
    struct Tap {
      double at;
      std::string key;
      int hold;
    };
    std::vector<Tap> taps;
    const char* v = std::getenv("RL_KEY_TEST");
    std::string text = v != nullptr ? v : "";
    for (size_t from = 0; from < text.size();) {
      const size_t end = std::min(text.find(' ', from), text.size());
      const std::string item = text.substr(from, end - from);
      from = end + 1;
      const size_t key = item.find(':');
      if (key == std::string::npos) continue;
      const size_t hold = item.find(':', key + 1);
      taps.push_back({std::atof(item.c_str()), item.substr(key + 1, hold == std::string::npos ? hold : hold - key - 1),
                      hold == std::string::npos ? 0 : std::atoi(item.c_str() + hold + 1)});
    }
    if (taps.empty()) return;
    std::thread([this, taps] {
      const auto start = std::chrono::steady_clock::now();
      for (const Tap& tap : taps) {
        std::this_thread::sleep_until(start + std::chrono::milliseconds(int64_t(tap.at * 1000.0)));
        for (int ms = 0; ms <= tap.hold; ms += 33) {
          if (ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(33));
          app_context().CallInUIThread([this, name = tap.key, repeat = ms > 0, last = ms + 33 > tap.hold] {
            rex::ui::KeyEvent e(window(), rex::ui::ParseVirtualKey(name), 1, repeat, false, false, false, false);
            if (settings_menu_) settings_menu_->TapKey(e, last);
            const bool menus = e.is_handled();
            if (!menus) static_cast<rex::ui::WindowInputListener*>(this)->OnKeyDown(e);
            if (!repeat || last) {
              REXLOG_WARN("RL_KEY_TEST: {}{}: {}", name, repeat ? " (last repeat)" : "",
                          menus ? "the settings menu kept it" : e.is_handled() ? "a key bind ran" : "nobody took it");
            }
          });
        }
      }
    }).detach();
  }

  // RL_QUIT_AFTER=<seconds>: quits by itself that long after the start, in the
  // set-up window as in the game, by the same way out as the menu's Quit.
  void StartQuitTest() {
    const char* v = std::getenv("RL_QUIT_AFTER");
    const double after = v != nullptr ? std::atof(v) : 0.0;
    if (after <= 0.0) return;
    std::thread([this, after] {
      std::this_thread::sleep_for(std::chrono::milliseconds(int64_t(after * 1000.0)));
      RequestQuit("RL_QUIT_AFTER");
    }).detach();
  }

#ifdef RALLY_EMULATED_GPU
  // RL_CLICK_TEST=<seconds>:<x>,<y>, with the emulated renderer: one click at that
  // place of the SDK's settings screen, handed to its ImGui here in the program.
  // Nothing is sent to any window and the mouse does not move.
  void StartClickTest() {
    const char* v = std::getenv("RL_CLICK_TEST");
    double at = 0.0;
    float x = 0.0f, y = 0.0f;
    if (v == nullptr || std::sscanf(v, "%lf:%f,%f", &at, &x, &y) != 3) return;
    std::thread([this, at, x, y] {
      std::this_thread::sleep_for(std::chrono::milliseconds(int64_t(at * 1000.0)));
      for (int step = 0; step < 3; ++step) {   // there, down, up
        app_context().CallInUIThread([this, step, x, y] {
          if (imgui_drawer() == nullptr) return;
          ImGuiIO& io = imgui_drawer()->GetIO();
          io.AddMousePosEvent(x, y);
          if (step > 0) io.AddMouseButtonEvent(0, step == 1);
          if (step == 2) REXLOG_WARN("RL_CLICK_TEST: clicked at {}, {}", x, y);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
      }
    }).detach();
  }
#endif

  // F11 is remembered for the next start, as in daytona_recomp: only that one line
  // of rally.ini is written, when the window really went into or out of fullscreen
  // in this run. (A change made in the settings menu is written when that closes.)
  // From the pre-draw hook.
  void RememberFullscreen() {
    std::string now = rex::cvar::GetFlagByName("fullscreen");
    if (now == fullscreen_saved_ || window() == nullptr || (now == "true") != window()->IsFullscreen()) return;
    fullscreen_saved_ = std::move(now);
    if (settings_menu_->ChangedFullscreen(fullscreen_saved_)) return;
    const bool saved = rl_settings::SaveKey(config_path_copy_, "Display", "fullscreen", fullscreen_saved_);
    REXLOG_WARN("rally.ini: fullscreen = {}{}", fullscreen_saved_, saved ? "" : " could not be saved");
  }

  // Every two seconds the renderer hears which screen the window is on, asked on the
  // thread the window belongs to: another one can offer other ways to show a picture
  // (rl_plume::WindowIsOn). From the pre-draw hook, and from the set-up window's frames.
  void TellScreen() {
    const auto now = std::chrono::steady_clock::now();
    if (now - screen_asked_ < std::chrono::seconds(2)) return;
    screen_asked_ = now;
    app_context().CallInUIThread([] { TellRendererTheScreen(); });
  }

  // From the pre-draw hook, until this start's check has its answer. Where nothing is
  // installed by itself (not Windows) a newer version is a notice in the running game; on
  // Windows it was asked about before. Looking also writes the check's one line in the log.
  void TellOfNewVersion() {
    if (told_of_version_) return;
    using Found = pmenu::update::StartCheck::Found;
    const Found found = rl_updates::AtStart().Look();
    if (found == Found::kWaiting) return;
    told_of_version_ = true;
#ifndef _WIN32
    if (found != Found::kNewer) return;
    settings_menu_->NoticeIn(pmenu::NoticeAt::TopCentre, "",
                             pmenu::setup_update_notice(rl_updates::AtStart().release().tag, RALLY_STR(RALLY_VERSION)), {},
                             10.0f);
#endif
  }

  // The game's thread, at every picture: "Preparing shaders: 412 of 1056" at the bottom
  // left while the renderer's builder threads are busy. On a first start the game's
  // screens wait for their shaders (5 s on a fast PC, perhaps 30 on a slow one)
  // and would otherwise look stuck. Only once they have been busy for half a second:
  // a shader or two made in the middle of a race is not worth a flash.
  void ShowShaderCount() {
    using clock = std::chrono::steady_clock;
    uint32_t done = 0, total = 0;
    if (!rl_plume::ShaderBuildProgress(done, total)) {
      shaders_busy_since_ = {};
      if (shader_notice_ != 0) settings_menu_->NoticeDrop(std::exchange(shader_notice_, 0));
      return;
    }
    if (shaders_busy_since_ == clock::time_point{}) shaders_busy_since_ = clock::now();
    if (clock::now() - shaders_busy_since_ < std::chrono::milliseconds(500)) return;
    const std::string text = "Preparing shaders: " + std::to_string(done) + " of " + std::to_string(total);
    if (shader_notice_ != 0) settings_menu_->NoticeText(shader_notice_, "", text);
    else shader_notice_ = settings_menu_->NoticeKeep(pmenu::NoticeAt::BottomLeft, "", text);
  }

  // UI thread.
  static void TellRendererTheScreen() {
    int count = 0;
    if (SDL_Window** windows = SDL_GetWindows(&count)) {
      if (count > 0) rl_plume::WindowIsOn(SDL_GetDisplayForWindow(windows[0]));
      SDL_free(windows);
    }
  }

  void RequestQuit(const char* source) {
    REXLOG_WARN("Quit requested ({})", source);
    app_context().CallInUIThread([this] {
      if (settings_menu_) settings_menu_->SaveNow();   // quit from the open menu
      if (MayEnd()) CloseWindow();
    });
  }

  void CloseWindow() {
    if (rex::ui::Window* w = window()) w->RequestClose();
  }

  // Every way out asks this first (UI thread; daytona_recomp's). False while the
  // set-up window's update is exchanging the program's files: the window then
  // stays and closes by itself as soon as that is over, or after 15 s (an exchange
  // that was cut off is put right at the next start: rl_updates::FinishUpdate).
  // Windows does not ask when it shuts down or the user logs off: that cuts the
  // exchange like a crash.
  //
  // Two have to agree, and both are asked every time, a retry included: the updater's
  // own hold, and the pages (will_close, then exchange: see SetupPages::exchange).
  bool MayEnd() {
    using clock = std::chrono::steady_clock;
    using Exchange = pmenu::SetupExchange;
    pmenu::SetupPages* const pages = SetupWindowPages();
    const bool waited = end_asked_ != clock::time_point{};
    if (pages != nullptr) pages->will_close(true);
    if (pmenu::update::HoldExit()) {
      const Exchange state = pages != nullptr ? pages->exchange() : Exchange::None;
      if (state == Exchange::Failed) {
        // Closing now, nobody would ever know: it stays, and says why. Asked once
        // more, it closes.
        REXLOG_WARN("update: the install failed; the window stays open to say so");
        pmenu::update::ReleaseExit();
        end_asked_ = {};
        return false;
      }
      if (state != Exchange::GoesOn) {
        if (waited) REXLOG_WARN("update: the files are in place; closing now");
        return true;
      }
      pmenu::update::ReleaseExit();   // the files are done, the answer is on its way
    }
    if (!waited) {
      end_asked_ = clock::now();
      REXLOG_WARN("update: asked to close while the files are being exchanged; waiting for that");
    }
    if (clock::now() - end_asked_ >= std::chrono::seconds(15)) {
      REXLOG_WARN("update: the exchange of the files did not end in 15 s; closing now");
      return true;
    }
    if (!end_retry_) {
      end_retry_ = SDL_AddTimer(
                       100,
                       [](void* self, SDL_TimerID, Uint32) -> Uint32 {
                         auto* app = static_cast<RallyApp*>(self);
                         app->app_context().CallInUIThread([app] {
                           app->end_retry_ = false;
                           // (Nobody waits any more: a second click had the answer that the install failed.)
                           if (app->end_asked_ == clock::time_point{}) return;
                           if (app->MayEnd()) app->CloseWindow();
                         });
                         return 0;   // one shot
                       },
                       this) != 0;
    }
    return false;
  }

  std::filesystem::path config_path_copy_;   // rally.ini: beside the exe, or in --data_root
  std::string fullscreen_saved_;   // the fullscreen setting as rally.ini last had it from this run
  std::chrono::steady_clock::time_point screen_asked_{};   // TellScreen
  std::chrono::steady_clock::time_point end_asked_{};   // MayEnd: when it first had to say no
  bool end_retry_ = false;                              // MayEnd: it asks again by itself
  // Destroyed in reverse order: the menu, its pictures, the set-up window's frames, then the drawer, then its back end.
  std::unique_ptr<rex::ui::ImmediateDrawer> overlay_immediate_;
  std::unique_ptr<rex::ui::ImGuiDrawer> overlay_imgui_;
  // The native renderer draws the overlay when the game presents. Before the game runs nothing does, so while the set-up
  // window is up these show a frame about sixty times a second, each on the UI thread (rl_plume::PresentOverlayOnly).
  pmenu::rexglue::SetupFrames setup_frames_;
  pmenu::rexglue::CheckingFrames checking_;   // WaitForStartCheck
  bool told_of_version_ = false;     // TellOfNewVersion
  std::unique_ptr<rex::ui::AchievementIconCache> achievement_icons_;   // the pictures the menu shows
  std::unique_ptr<rl_menu::GameMenu> settings_menu_;   // the native renderer's; made before the game runs
  std::atomic<int> achievements_key_requests_{0};
  std::chrono::steady_clock::time_point shaders_busy_since_{};   // ShowShaderCount, as is the next
  int shader_notice_ = 0;                                        // 0: not up
};

REX_DEFINE_APP(rally, RallyApp::Create)
