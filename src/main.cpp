// SEGA Rally Online Arcade (XBLA) - ReXGlue static recompilation
// Title ID: 58410AC2
//
// The first form of the port: the game runs on the SDK's emulated GPU
// (--gpu_plugin=xenos). That renderer is here as a reference to build and
// check a native renderer against, the way daytona_recomp's was built; it is
// not meant to be the product.

#include "rally_init.h"
#include "rl_plume.h"

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/logging/api.h>
#include <rex/rex_app.h>

#include <filesystem>
#include <memory>
#include <string>

#define RALLY_STR2(x) #x
#define RALLY_STR(x) RALLY_STR2(x)

class RallyApp : public rex::ReXApp {
 public:
  using rex::ReXApp::ReXApp;

  static std::unique_ptr<rex::ui::WindowedApp> Create(rex::ui::WindowedAppContext& ctx) {
    return std::unique_ptr<RallyApp>(new RallyApp(ctx, "rally", PPCImageConfig));
  }

 protected:
  void OnConfigurePaths(rex::PathConfig& paths) override {
    const std::filesystem::path exe_dir = rex::filesystem::GetExecutableFolder();
    paths.cache_root = exe_dir / "cache";
    // A 1280x720 window with the whole picture shown, not the SDK's fullscreen
    // with a cropped safe area. Defaults only: the command line and a config
    // file still win.
    rex::cvar::SetDefault("fullscreen", "false");
    rex::cvar::SetDefault("window_width", "1280");
    rex::cvar::SetDefault("window_height", "720");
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
    if (paths.game_data_root.empty()) {
      paths.game_data_root = exe_dir / "assets";
    }
  }

  void OnPreSetup(rex::RuntimeConfig& config) override {
    // Since the SDK's GPU-plugin split an empty gpu_plugin means "no GPU":
    // name the emulated renderer unless the command line named one.
    if (config.gpu_plugin.empty()) {
      config.gpu_plugin = "xenos";
    }
    // The game leaves texture fetch constants of the "invalid" type bound
    // (about 70 warnings a second on the attract screen); the emulated GPU
    // refuses such a draw unless told otherwise. Same setting as daytona_recomp.
    rex::cvar::SetFlagByName("gpu_allow_invalid_fetch_constants", "true");
    // --gpu_plugin=plume: the native renderer, being built. That plugin keeps
    // the game running and draws nothing; src/rl_plume.cpp draws.
    rl_plume::SetEnabled(config.gpu_plugin == "plume");
  }

  void OnPreLaunchModule() override {
    if (auto* wnd = window()) {
      wnd->SetTitle("SEGA Rally Online Arcade v" RALLY_STR(RALLY_VERSION));
      // One window: the native renderer presents into this one.
      if (rl_plume::Enabled()) rl_plume::SetHostWindow(wnd->GetNativeWindowHandle());
    }
  }
};

REX_DEFINE_APP(rally, RallyApp::Create)
