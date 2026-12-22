// SEGA Rally Online Arcade (XBLA) - ReXGlue static recompilation
// Title ID: 58410AC2
//
// The game is drawn by the port's native renderer (src/rl_plume.cpp) by
// default. The SDK's emulated GPU (--gpu_plugin=xenos) stays as the reference
// the native renderer is checked against, as in daytona_recomp.

#include "rally_init.h"
#include "rl_aspect.h"
#include "rl_null_audio.h"
#include "rl_overlay_font.h"
#include "rl_plume.h"
#include "rl_settings.h"
#include "rl_frame_rate.h"
#include "rl_settings_rows.h"

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/input/input_system.h>
#include <rex/logging/api.h>
#include <rex/rex_app.h>
#include <rex/runtime.h>
#include <rex/ui/imgui_dialog.h>
#include <rex/ui/imgui_drawer.h>
#include <rex/ui/immediate_drawer.h>
#include <rex/ui/keybinds.h>
#include <rex/ui/overlay/settings_overlay.h>

#include <imgui.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {
// The overlay's drawer, for the "are the pads taken by a dialog" question the
// input system asks from the game's threads.
std::atomic<rex::ui::ImGuiDrawer*> g_pad_claim_drawer{nullptr};

// The overlay's font, as in daytona_recomp: the SDK's own is a 10 px pixel font
// stretched through a linear filter, soft at every size and the same size on a
// 720p window and a 4K one. Roboto Medium (rl_overlay_font.h, embedded) is
// baked at a ladder of sizes and picked for the window's height each frame, so
// it is drawn 1:1 at the size it was made at and grows with the window.
constexpr float kOverlayFontSizes[] = {15.0f, 18.0f, 22.0f, 27.0f, 33.0f, 40.0f, 50.0f};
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
// is too big; nullptr before the atlas is built (the SDK's own font then).
// Then the player's "Settings text size" steps up from there (rl_settings_rows.cpp).
ImFont* PickOverlayFont(float display_height) {
  return rl_settings::PickFontWithSteps(g_overlay_fonts, kOverlayFontSizes, int(std::size(kOverlayFontSizes)),
                                        display_height);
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

class RallyApp : public rex::ReXApp {
 public:
  using rex::ReXApp::ReXApp;

  ~RallyApp() override {
    // The renderer lets go of the overlay before its objects are destroyed
    // (both calls wait for a swap in progress).
    if (overlay_imgui_ != nullptr) {
      rl_plume::SetOverlayPreDraw(nullptr);
      rl_plume::SetImGuiDrawer(nullptr);
      g_pad_claim_drawer.store(nullptr);
      rex::ui::UnregisterBind("bind_settings");
      // A shader notice still up owns itself; nothing draws it any more, so it
      // goes here, before the drawer it is registered with.
      delete g_shader_notice;
    }
  }

  static std::unique_ptr<rex::ui::WindowedApp> Create(rex::ui::WindowedAppContext& ctx) {
    return std::unique_ptr<RallyApp>(new RallyApp(ctx, "rally", PPCImageConfig));
  }

 protected:
  void OnConfigurePaths(rex::PathConfig& paths) override {
    const std::filesystem::path exe_dir = rex::filesystem::GetExecutableFolder();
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
    // comes between the two.
    rl_settings::ConfigurePaths(exe_dir, paths);
    if (paths.game_data_root.empty()) {
      paths.game_data_root = exe_dir / "assets";
    }
    // The translated shaders go in the cache folder, not beside the executable,
    // whose folder may not be writable.
    rl_plume::SetShaderFileFolder(paths.cache_root);
    config_path_copy_ = paths.config_path;
  }

  // The settings screen's "Save to config": back into rally.ini, each setting
  // in its own section.
  bool OnSaveSettings() override { return rl_settings::SaveWithRows(config_path_copy_); }

  // The overlay under the native renderer. Its GPU plugin (plume) declines
  // presentation, so the SDK makes neither an ImGui drawer nor
  // the F4 key: the app owns both, as in daytona_recomp, and rl_plume draws.
  // (Under the emulated renderer the SDK has its own overlay and this is not
  // used.)
  void OnPostSetup() override {
    rl_settings::OnPostSetup();
    rl_settings::InstallOverlayRows();
    if (!rl_plume::Enabled() || imgui_drawer() != nullptr || window() == nullptr) return;
    overlay_immediate_ = rl_plume::CreateImmediateDrawer();
    overlay_imgui_ = std::make_unique<rex::ui::ImGuiDrawer>(window(), 64, &AddOverlayFonts);
    rex::ui::SetSettingsOverlayFontPicker(&PickOverlayFont);
    rl_settings::SetOverlayFontsReady(true);
    overlay_imgui_->SetImmediateDrawer(overlay_immediate_.get());
    rl_plume::SetImGuiDrawer(overlay_imgui_.get());

    // While a dialog is up the pads move through it, and the game sees none.
    if (rex::Runtime* rt = runtime()) {
      if (auto* input = static_cast<rex::input::InputSystem*>(rt->input_system())) {
        g_pad_claim_drawer.store(overlay_imgui_.get());
        input->SetGamepadsClaimedCallback([] {
          const rex::ui::ImGuiDrawer* drawer = g_pad_claim_drawer.load();
          return drawer != nullptr && drawer->HasGamepadNavigation();
        });
      }
    }

    // F4 only counts a request (this runs on the window's thread); the dialog
    // is made and destroyed on the game's thread, in the hook below, where it
    // cannot race the draw that walks the dialog list.
    rex::ui::RegisterBind("bind_settings", "F4", "Toggle settings overlay",
                          [this] { overlay_toggle_requests_.fetch_add(1); });
    // RL_TEST_OPEN_SETTINGS=<swap>: open the settings screen at that swap, for
    // a check that needs no key press.
    const char* test = std::getenv("RL_TEST_OPEN_SETTINGS");
    const uint64_t test_swap = test != nullptr ? std::strtoull(test, nullptr, 10) : 0;
    rl_plume::SetOverlayPreDraw([this, test_swap] {
      if (test_swap != 0 && ++overlay_swaps_ == test_swap) overlay_toggle_requests_.fetch_add(1);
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
      // RL_TEST_SAVE_SETTINGS=<name>=<value>: a second later set that setting
      // and save, as the screen's "Save to config" would.
      if (test_swap != 0 && overlay_swaps_ == test_swap + 60) {
        if (const char* change = std::getenv("RL_TEST_SAVE_SETTINGS")) {
          const std::string text = change;
          const size_t eq = text.find('=');
          if (eq != std::string::npos) rex::cvar::SetFlagByName(text.substr(0, eq), text.substr(eq + 1));
          std::string why;
          const bool saved = rl_settings::SaveWithRows(config_path_copy_, &why);
          REXLOG_WARN("rally: test save of '{}': {}", text, saved ? "saved" : "not saved: " + why);
        }
      }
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
      const int toggles = overlay_toggle_requests_.exchange(0);
      if ((toggles & 1) == 0) return;   // an even count cancels out
      if (overlay_settings_ != nullptr) {
        overlay_settings_.reset();
        return;
      }
      overlay_settings_ = std::make_unique<rex::ui::SettingsDialog>(overlay_imgui_.get(), config_path_copy_);
      overlay_settings_->SetSaveHandler([this] {
        std::string why;
        const bool saved = rl_settings::SaveWithRows(config_path_copy_, &why);
        if (overlay_settings_ != nullptr) {
          overlay_settings_->SetSaveNotice(saved ? "Saved" : "Not saved: " + why, !saved);
        }
      });
      // B on a pad with nothing left to back out of: close, at the next swap.
      overlay_settings_->SetCloseHandler([this] { overlay_toggle_requests_.fetch_add(1); });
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
    rl_settings::LogWarnings();   // what rally.ini said that was not understood
  }

  void OnPreLaunchModule() override {
    if (auto* wnd = window()) {
      wnd->SetTitle("SEGA Rally Online Arcade v" RALLY_STR(RALLY_VERSION));
      // One window: the native renderer presents into this one.
      if (rl_plume::Enabled()) rl_plume::SetHostWindow(wnd->GetNativeWindowHandle());
      rl_frame_rate::ReadDisplayRate(wnd->GetNativeWindowHandle());
    }
  }

 private:
  std::filesystem::path config_path_copy_;   // where the settings screen saves (rally.ini beside the exe)
  // Destroyed in reverse order: the dialog, then the drawer, then its back end.
  std::unique_ptr<rex::ui::ImmediateDrawer> overlay_immediate_;
  std::unique_ptr<rex::ui::ImGuiDrawer> overlay_imgui_;
  std::unique_ptr<rex::ui::SettingsDialog> overlay_settings_;
  std::atomic<int> overlay_toggle_requests_{0};
  uint64_t overlay_swaps_ = 0;
  std::chrono::steady_clock::time_point shaders_busy_since_{};   // the game's thread only
};

REX_DEFINE_APP(rally, RallyApp::Create)
