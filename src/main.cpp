// SEGA Rally Online Arcade (XBLA) - ReXGlue static recompilation
// Title ID: 58410AC2
//
// The game is drawn by the port's native renderer (src/rl_plume.cpp) by
// default. The SDK's emulated GPU (--gpu_plugin=xenos) stays as the reference
// the native renderer is checked against, as in daytona_recomp.

#include "rally_init.h"
#include "launcher/launcher_dialog.h"
#include "rl_achievements.h"
#include "rl_aspect.h"
#include "rl_commit.h"
#include "rl_data_folder.h"
#include "rl_game_files.h"
#include "rl_hud.h"
#include "rl_menu.h"
#include "rl_null_audio.h"
#include "rl_overlay_font.h"
#include "rl_pause.h"
#include "rl_plume.h"
#include "rl_prepare.h"
#include "rl_settings.h"
#include "rl_frame_rate.h"
#include "rl_settings_rows.h"
#include "rl_start_hint.h"
#include "rl_stick.h"
#include "rl_timing_probe.h"
#include "rl_updates.h"
#include "rl_wheel.h"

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
#include <rex/ui/imgui_dialog.h>
#include <rex/ui/imgui_drawer.h>
#include <rex/ui/immediate_drawer.h>
#include <rex/ui/keybinds.h>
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

// The set-up window (src/launcher), the same one daytona_recomp has. It opens by
// itself when the game data root holds no default.xex; these are the other ways in.
REXCVAR_DEFINE_BOOL(rally_setup, false, "Rally", "Open the set-up window at start even when the game is installed");
REXCVAR_DEFINE_STRING(rally_setup_source, "", "Rally",
                      "Set up from this file or folder with no clicks (your package, a folder or an archive), "
                      "then play");
REXCVAR_DEFINE_BOOL(rally_setup_no_copy, false, "Rally",
                    "With --rally_setup_source: play the game from where it is instead of copying it");
// The updater (src/update, rl_updates.h).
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

// The overlay's font, as in daytona_recomp: the SDK's own is a 10 px pixel font
// stretched through a linear filter, soft at every size and the same size on a
// 720p window and a 4K one. Roboto Medium (rl_overlay_font.h, embedded) is
// baked at a ladder of sizes and picked for the window's height each frame, so
// it is drawn 1:1 at the size it was made at and grows with the window. 16, 23, 30
// and 45 are the settings menu's normal text at 800, 1080, 1440 and 2160 lines; the
// last two are its larger text in a 4K window.
constexpr float kOverlayFontSizes[] = {15.0f, 16.0f, 18.0f, 22.0f, 23.0f, 27.0f, 30.0f,
                                       33.0f, 40.0f, 45.0f, 50.0f, 62.0f, 76.0f};
constexpr bool MenuOnly(float size) { return size == 16.0f || size == 23.0f || size == 30.0f || size == 45.0f; }
ImFont* g_overlay_fonts[std::size(kOverlayFontSizes)] = {};

void AddOverlayFonts(ImFontAtlas* atlas) {
  static const ImWchar kRanges[] = {0x0020, 0x00FF, 0x2013, 0x2014, 0x2018, 0x2019, 0x201C,
                                    0x201D, 0x2022, 0x2022, 0x2026, 0x2026, 0};
  for (size_t i = 0; i < std::size(kOverlayFontSizes); ++i) {
    ImFontConfig config;
    config.OversampleH = 2;
    config.OversampleV = 1;
    std::snprintf(config.Name, sizeof(config.Name), "Roboto Medium %.0fpx (overlay)", kOverlayFontSizes[i]);
    g_overlay_fonts[i] = atlas->AddFontFromMemoryCompressedTTF(
        rl_overlay_font_compressed_data, int(rl_overlay_font_compressed_size), kOverlayFontSizes[i], &config,
        kRanges);
  }
}

// 25.7 px wanted at 1080 lines: the 22 px font; 34 at 1440: 33; 17 at 720: 15.
// The largest size that does not exceed the wish, the smallest when even that
// is too big; nullptr before the atlas is built (the SDK's own font then). For
// the set-up window and the small notices; the settings menu picks its own.
ImFont* PickOverlayFont(float display_height) {
  const float want = display_height / 42.0f;
  ImFont* best = nullptr;
  for (size_t i = 0; i < std::size(kOverlayFontSizes); ++i) {
    if (g_overlay_fonts[i] == nullptr || MenuOnly(kOverlayFontSizes[i])) continue;
    if (best == nullptr || kOverlayFontSizes[i] <= want) best = g_overlay_fonts[i];
  }
  return best;
}

// "Preparing shaders: 412 of 1056", small, at the bottom left of the picture,
// while the renderer's builder threads are busy: on a first start the game's
// screens wait for their shaders (5 s on a fast PC, perhaps 30 on a slow one)
// and would otherwise look stuck. Takes no input and leaves the pads to the
// game. Opened from the overlay hook (on the game's thread); it closes itself,
// and deletes itself, when the builders are done.
class ShaderNotice;
ShaderNotice* g_shader_notice = nullptr;   // the game's thread only

class ShaderNotice final : public rex::ui::ImGuiDialog {
 public:
  explicit ShaderNotice(rex::ui::ImGuiDrawer* drawer) : ImGuiDialog(drawer) { g_shader_notice = this; }
  ~ShaderNotice() override { g_shader_notice = nullptr; }

 protected:
  void OnDraw(ImGuiIO& io) override {
    uint32_t done = 0, total = 0;
    if (!rl_plume::ShaderBuildProgress(done, total)) {
      Close();
      return;
    }
    ImFont* font = PickOverlayFont(io.DisplaySize.y);
    if (font != nullptr) ImGui::PushFont(font, font->LegacySize);
    const float margin = io.DisplaySize.y * 0.03f;
    ImGui::SetNextWindowPos(ImVec2(margin, io.DisplaySize.y - margin), ImGuiCond_Always, ImVec2(0.0f, 1.0f));
    ImGui::SetNextWindowBgAlpha(0.6f);
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                        ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                                        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings;
    if (ImGui::Begin("##rl_shader_notice", nullptr, kFlags)) {
      ImGui::Text("Preparing shaders: %u of %u", done, total);
    }
    ImGui::End();
    if (font != nullptr) ImGui::PopFont();
  }
};
}  // namespace

#define RALLY_STR2(x) #x
#define RALLY_STR(x) RALLY_STR2(x)

// The SDK's rex_app.cpp, which this port compiles itself, calls this in place of
// its ShowSimpleMessageBox (CMakeLists.txt): a launch that fails puts no box on
// the screen of an unattended run (RECOMP_NO_BOXES). It has logged the text
// already.
namespace rex {
void ShowOrLogMessageBox(SimpleMessageBoxType type, std::string_view message) {
  if (recomp::update::BoxesOff()) {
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
    if (rex::ui::Window* w = window()) w->RemoveListener(&focus_watch_);
    // The set-up window's frame ticker posts to the UI thread; it goes first.
    StopSetupFrames();
    // The renderer lets go of the overlay before its objects are destroyed
    // (each of these calls waits for a swap in progress).
    if (overlay_imgui_ != nullptr) {
      rl_plume::SetOverlayPreDraw(nullptr);
      rl_plume::SetOverlayPrepare(nullptr);
      rl_plume::SetImGuiDrawer(nullptr);
      rex::ui::UnregisterBind("bind_achievements");
      // A shader notice still up owns itself; nothing draws it any more, so it
      // goes here, before the drawer it is registered with.
      delete g_shader_notice;
      rl_start_hint::Shutdown();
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
      const int code = rl_prepare::Run(rex::to_path(REXCVAR_GET(game)), data_root, rl_game_files::kGameSha1);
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
  }

  // UI thread; the window exists, the game has not started. The set-up window
  // (src/launcher, daytona_recomp's) decides here. It opens when:
  //   a) the game data root holds no default.xex (a fresh copy of the port),
  //   b) --rally_setup,
  //   c) --rally_setup_source=<path> (scripted: installs from that path with no
  //      clicks, then plays),
  //   d) the folder rally.ini's game_path names is gone,
  //   e) --update: it opens on its Updates page and checks for a newer release at once.
  // Anything else goes straight into the game, as before: a build-folder run
  // with --game_data_root=extracted never sees it.
  std::optional<rex::PathConfig> OnFinalizePaths(const rex::PathConfig& defaults,
                                                 std::function<void(rex::PathConfig)> resume) override {
    namespace launcher = rally::launcher;
    const std::filesystem::path exe_dir = rex::filesystem::GetExecutableFolder();
    const std::filesystem::path data_root = rl_data_folder::InUse().root;
    const std::filesystem::path base_dir = data_root.empty() ? exe_dir : data_root;
    const std::string auto_source = REXCVAR_GET(rally_setup_source);
    REXLOG_WARN("{}", rl_data_folder::LogLine(defaults.user_data_root));
    if (!rl_data_folder::OldSaves().empty()) REXLOG_WARN("data folder: {}", rl_data_folder::OldSaves());
    rl_updates::LogNotes();
    StartQuitTest();
    const bool update_asked = REXCVAR_GET(update) && !rl_updates::ByLauncher();
    if (rl_updates::ByLauncher()) REXLOG_WARN("update: off. {}", rl_updates::kByLauncher);
    const bool asked = REXCVAR_GET(rally_setup) || update_asked;
    const bool game_missing = !g_missing_game_path.empty();
    const bool have_game = !game_missing && launcher::GameInPlace(defaults.game_data_root);
    // Install puts the game in the port's own folder: the game data root, unless
    // that is a folder the player chose to play from (never written to).
    const std::filesystem::path install_dir =
        g_root_source != RootSource::kIni ? defaults.game_data_root : OwnGameFolder(exe_dir, data_root);
    // What a set-up that was closed in the middle of opening an archive left
    // beside it. (Not beside a folder named with --game_data_root: that one is
    // the player's.)
    if (const int gone = g_root_source == RootSource::kExplicit ? 0 : launcher::RemoveInstallLeftovers(install_dir);
        gone > 0) {
      REXLOG_WARN("Launcher: removed {} folder(s) an interrupted set-up left beside {}", gone,
                  rex::path_to_utf8(install_dir));
    }
    const std::filesystem::path seen_files = defaults.cache_root / "rally_game_files.txt";
    if (have_game && !asked && auto_source.empty()) {
      rl_game_files::EndIfDamaged(defaults.game_data_root, seen_files);
      return defaults;
    }

    // Who draws it. With the emulated renderer the SDK has a drawer and a
    // presenter that repaints by itself. Under the native renderer the app owns
    // the overlay and nothing presents before the game runs, so this app shows
    // the frames itself (SetupTick).
    rex::ui::ImGuiDrawer* drawer = imgui_drawer();
    const bool own_frames = drawer == nullptr && rl_plume::Enabled();
    if (own_frames && window() != nullptr) {
      rl_plume::SetHostWindow(window()->GetNativeWindowHandle());
      EnsureOverlayStack();
      drawer = overlay_imgui_.get();
    }
    // (RL_UPDATE_BOXES=1, with RECOMP_NO_BOXES: a test of the message-box route, as
    // if there were no set-up window.)
    if (update_asked && recomp::update::BoxesOff() && std::getenv("RL_UPDATE_BOXES") != nullptr) {
      rl_updates::RunMessageBoxes();
    }
    if (drawer == nullptr) {
      if (update_asked) rl_updates::RunMessageBoxes();
      REXLOG_WARN("Launcher: no overlay drawer, so no set-up window; the missing game data is reported the old way");
      return defaults;
    }

    launcher::LauncherDialog::Env env;
    env.exe_dir = exe_dir;
    env.base_dir = base_dir;
    env.assets_dir = install_dir;
    env.current_root = defaults.game_data_root;
    env.current_is_in_place = g_root_source == RootSource::kIni;
    env.missing_game_path = g_missing_game_path;
    env.version = RALLY_STR(RALLY_VERSION);
    env.native_window = window() ? window()->GetNativeWindowHandle() : nullptr;
    env.gamedata = launcher::ScanGamedata(base_dir);
    env.images.push_back({"SEGA Rally Online Arcade (Xbox Live Arcade)", rl_game_files::kGameSha1});
    env.auto_source = rex::to_path(auto_source);
    env.auto_no_copy = REXCVAR_GET(rally_setup_no_copy);
    env.update = rl_updates::Config();
    env.open_update = update_asked;
    if (rl_updates::ByLauncher()) env.no_updates = rl_updates::kByLauncher;
    env.old_saves = rl_data_folder::OldSaves();
    env.pick_font = &PickOverlayFont;
    env.reason = !auto_source.empty() || asked ? launcher::LauncherDialog::Reason::kAsked
                 : game_missing                ? launcher::LauncherDialog::Reason::kGameMissing
                                               : launcher::LauncherDialog::Reason::kNoGame;
    REXLOG_WARN("Launcher: set-up window opens ({}; game data root {}; gamedata has {} file(s); drawn by {})",
                !auto_source.empty() ? "scripted source"
                : game_missing       ? "the folder in rally.ini game_path is gone"
                : update_asked       ? "--update"
                : asked              ? "asked for"
                                     : "no default.xex",
                rex::path_to_utf8(defaults.game_data_root), env.gamedata.files.size(),
                own_frames ? "the native renderer" : "the SDK's presenter");
    env.on_quit = [this] { RequestQuit("set-up window"); };
    env.on_remember_game = [ini = config_path_copy_, base_dir](const std::filesystem::path& game) {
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
    env.on_play = [this, resume = std::move(resume), defaults, seen_files,
                   own_frames](const std::filesystem::path& game_root) {
      REXLOG_WARN("Launcher: Play; starting the game from {}",
                  rex::path_to_utf8(game_root.empty() ? defaults.game_data_root : game_root));
      rex::PathConfig paths = defaults;
      if (!game_root.empty()) paths.game_data_root = game_root;
      app_context().CallInUIThreadDeferred([this, resume, paths, seen_files, own_frames] {
        // One more frame, now with no dialog on it: the window is cleared while
        // the game loads, instead of showing the set-up window's last frame.
        if (own_frames) rl_plume::PresentOverlayOnly();
        StopSetupFrames();
        rl_game_files::EndIfDamaged(paths.game_data_root, seen_files);
        resume(paths);
      });
    };
    if (rex::ui::Window* w = window()) {
      w->SetTitle("SEGA Rally Online Arcade v" RALLY_STR(RALLY_VERSION) " - set-up");
    }
    if (own_frames) {
      // The dialog is made by the first tick that gets a frame on screen (the
      // font atlas is uploaded by a frame with no dialog in it).
      setup_env_ = std::make_unique<launcher::LauncherDialog::Env>(std::move(env));
      StartSetupFrames();
    } else {
      new launcher::LauncherDialog(drawer, std::move(env));
    }
    return std::nullopt;
  }

  // A file dropped on the window goes into the set-up window's list (one file per event).
  void OnFileDrop(rex::ui::FileDropEvent& e) override {
    if (auto* dialog = rally::launcher::LauncherDialog::instance()) {
      REXLOG_WARN("Launcher: file dropped: {}", rex::path_to_utf8(e.filename()));
      dialog->AddSource(e.filename());
    }
  }

  // "Save to config" of the SDK's own settings screen (emulated renderer only):
  // back into rally.ini, each setting in its own section.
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
      rl_settings::InstallOverlayRows();
      StartKeyTest();
      StartClickTest();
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
      rl_start_hint::ShowOnce(overlay_imgui_.get(), &PickOverlayFont, rl_settings::WarningCount(),
                              rl_data_folder::WithoutProfile(rl_data_folder::OldSavesPlace()));
      if (auto unlocked = rl_achievements::TakeUnlocked(); !unlocked.empty()) {
        settings_menu_->ShowUnlocked(std::move(unlocked));
      }
      rl_updates::RunTest([this] { RequestQuit("quit and update"); });
      // The shader notice, once the builders have been busy for half a second:
      // a shader or two made in the middle of a race is not worth a flash.
      if (g_shader_notice == nullptr) {
        uint32_t done = 0, total = 0;
        if (!rl_plume::ShaderBuildProgress(done, total)) {
          shaders_busy_since_ = {};
        } else if (shaders_busy_since_ == std::chrono::steady_clock::time_point{}) {
          shaders_busy_since_ = std::chrono::steady_clock::now();
        } else if (std::chrono::steady_clock::now() - shaders_busy_since_ >= std::chrono::milliseconds(500)) {
          new ShaderNotice(overlay_imgui_.get());   // owns itself
          shaders_busy_since_ = {};
        }
      }
      if ((achievements_key_requests_.exchange(0) & 1) != 0) settings_menu_->ToggleAchievements();
      settings_menu_->Frame();   // reads its key and the pads, opens and closes
    });
  }

  void OnPreSetup(rex::RuntimeConfig& config) override {
    // Since the SDK's GPU-plugin split an empty gpu_plugin means "no GPU":
    // the native renderer unless the command line named one, as in
    // daytona_recomp. --gpu_plugin=xenos still gives the emulated renderer,
    // the reference the native one is checked against.
    if (config.gpu_plugin.empty()) {
      config.gpu_plugin = "plume";
    }
    // The game leaves texture fetch constants of the "invalid" type bound
    // (about 70 warnings a second on the attract screen); the emulated GPU
    // refuses such a draw unless told otherwise. Same setting as daytona_recomp.
    rex::cvar::SetFlagByName("gpu_allow_invalid_fetch_constants", "true");
    // plume: the native renderer. That plugin keeps the game running and draws
    // nothing; src/rl_plume.cpp draws.
    rl_plume::SetEnabled(config.gpu_plugin == "plume");
    if (config.gpu_plugin == "xenos") {
      REXLOG_WARN("--gpu_plugin=xenos: drawn by the emulated renderer, not the native one");
      rl_settings::TellEmulatedRenderer();
    }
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
    host.overlay.fonts.assign(std::begin(g_overlay_fonts), std::end(g_overlay_fonts));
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
  bool MayEnd() {
    using clock = std::chrono::steady_clock;
    using Dialog = rally::launcher::LauncherDialog;
    Dialog* const dialog = Dialog::instance();
    const bool waited = end_asked_ != clock::time_point{};
    if (recomp::update::HoldExit()) {
      if (!waited) return true;
      const auto state = dialog != nullptr ? dialog->TakeUpdateResult() : Dialog::UpdateState::kNone;
      if (state == Dialog::UpdateState::kFailed) {
        // Closing now, nobody would ever know: it stays, and says why. Asked once
        // more, it closes.
        REXLOG_WARN("update: the install failed; the window stays open to say so");
        recomp::update::ReleaseExit();
        end_asked_ = {};
        dialog->WillClose(false);
        return false;
      }
      if (state != Dialog::UpdateState::kGoesOn) {
        REXLOG_WARN("update: the files are in place; closing now");
        return true;
      }
      recomp::update::ReleaseExit();   // the files are done, the answer is on its way
    }
    if (!waited) {
      end_asked_ = clock::now();
      REXLOG_WARN("update: asked to close while the files are being exchanged; waiting for that");
      if (dialog != nullptr) dialog->WillClose(true);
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
                           if (app->MayEnd()) app->CloseWindow();
                         });
                         return 0;   // one shot
                       },
                       this) != 0;
    }
    return false;
  }

  // The set-up window's frames under the native renderer (daytona_recomp's).
  // The set-up window is an overlay dialog, and the native renderer only draws
  // the overlay when the game presents; before the game runs nothing does. So
  // while it is up, a small thread asks the UI thread for a frame about sixty
  // times a second and the UI thread shows one (rl_plume::PresentOverlayOnly).
  // Everything the dialog does therefore happens on the UI thread. (A function
  // that re-posts itself would not do: the UI loop runs its queue until it is
  // empty and would never get back to the window's own events.)
  void StartSetupFrames() {
    if (setup_frames_thread_.joinable()) return;
    setup_frames_stop_.store(false);
    setup_frames_active_ = true;
    setup_frames_thread_ = std::thread([this] {
      while (!setup_frames_stop_.load()) {
        if (!setup_tick_queued_.exchange(true)) {
          app_context().CallInUIThreadDeferred([this] {
            setup_tick_queued_.store(false);
            SetupTick();
          });
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
      }
    });
  }

  // UI thread (or the destructor). After this no tick shows a frame, so the
  // renderer is the game's alone from its first frame on.
  void StopSetupFrames() {
    setup_frames_active_ = false;
    setup_frames_stop_.store(true);
    if (setup_frames_thread_.joinable()) setup_frames_thread_.join();
  }

  // UI thread, one per frame while the set-up window is up.
  void SetupTick() {
    if (!setup_frames_active_) return;
    TellScreen();   // the pre-draw hook is not there yet
    const bool shown = rl_plume::PresentOverlayOnly();
    if (setup_env_ == nullptr) return;   // the dialog is up; that was its frame
    if (shown) {
      new rally::launcher::LauncherDialog(overlay_imgui_.get(), std::move(*setup_env_));
      setup_env_.reset();
      return;
    }
    // No frame yet: a window that has no size so far. Give it five seconds,
    // then start the old way, where the SDK says what is missing.
    if (++setup_frames_failed_ < 300) return;
    if (setup_env_->open_update) rl_updates::RunMessageBoxes();
    REXLOG_WARN("Launcher: the native renderer could not show the set-up window; starting without it");
    auto resume = std::move(setup_env_->on_play);
    setup_env_.reset();
    if (resume) resume({});
  }

  // The set-up window's frames (StartSetupFrames). setup_env_ holds the
  // dialog's settings until the first frame is on screen.
  std::unique_ptr<rally::launcher::LauncherDialog::Env> setup_env_;
  std::thread setup_frames_thread_;
  std::atomic<bool> setup_frames_stop_{false};
  std::atomic<bool> setup_tick_queued_{false};
  bool setup_frames_active_ = false;   // UI thread only
  int setup_frames_failed_ = 0;

  std::filesystem::path config_path_copy_;   // rally.ini: beside the exe, or in --data_root
  std::string fullscreen_saved_;   // the fullscreen setting as rally.ini last had it from this run
  std::chrono::steady_clock::time_point screen_asked_{};   // TellScreen
  std::chrono::steady_clock::time_point end_asked_{};   // MayEnd: when it first had to say no
  bool end_retry_ = false;                              // MayEnd: it asks again by itself
  // Destroyed in reverse order: the menu, then the drawer, then its back end.
  std::unique_ptr<rex::ui::ImmediateDrawer> overlay_immediate_;
  std::unique_ptr<rex::ui::ImGuiDrawer> overlay_imgui_;
  std::unique_ptr<rl_menu::GameMenu> settings_menu_;   // the native renderer's; made before the game runs
  std::atomic<int> achievements_key_requests_{0};
  std::chrono::steady_clock::time_point shaders_busy_since_{};   // the game's thread only
};

REX_DEFINE_APP(rally, RallyApp::Create)
