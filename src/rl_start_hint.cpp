// The start-up line of keys. See rl_start_hint.h. (daytona_recomp's
// DtStartupHint and ShowStartupHint, src/main.cpp there.)

#include "rl_start_hint.h"

#include <ports_menu/ports_menu.h>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ui/imgui_dialog.h>
#include <rex/ui/imgui_drawer.h>

#include <imgui.h>

#include <mutex>
#include <string>
#include <utility>

namespace rl_start_hint {
namespace {

class Hint;
Hint* g_hint = nullptr;   // the game's thread only, until Shutdown

// Top centre, or bottom centre for one that comes in a race, where the game has its
// course bar and countdown at the top. Fades in and out, takes no input and leaves the
// pads to the game; it closes itself, and is deleted by the drawer then.
class Hint final : public rex::ui::ImGuiDialog {
 public:
  Hint(rex::ui::ImGuiDrawer* drawer, ImFont* (*pick_font)(float), std::string text, bool in_race)
      : ImGuiDialog(drawer), pick_font_(pick_font), text_(std::move(text)), in_race_(in_race) {
    g_hint = this;
  }
  ~Hint() override { g_hint = nullptr; }

  void Restart(std::string text) {
    text_ = std::move(text);
    in_race_ = true;
    start_ = -1.0;
  }

 protected:
  void OnDraw(ImGuiIO& io) override {
    constexpr float kSeconds = 10.0f, kFadeIn = 0.3f, kFadeOut = 1.0f;
    // From the first picture it is drawn on, so a slow start does not eat it.
    if (start_ < 0.0) start_ = ImGui::GetTime();
    const float elapsed = float(ImGui::GetTime() - start_);
    if (elapsed >= kSeconds) {
      REXLOG_INFO("start hint: gone after {:.1f} s", elapsed);
      Close();
      return;
    }
    float alpha = 1.0f;
    if (elapsed < kFadeIn) {
      alpha = elapsed / kFadeIn;
    } else if (elapsed > kSeconds - kFadeOut) {
      alpha = (kSeconds - elapsed) / kFadeOut;
    }
    ImFont* font = pick_font_(io.DisplaySize.y);
    if (font != nullptr) ImGui::PushFont(font, font->LegacySize);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * (in_race_ ? 0.978f : 0.022f)),
                            ImGuiCond_Always, ImVec2(0.5f, in_race_ ? 1.0f : 0.0f));
    ImGui::SetNextWindowBgAlpha(0.65f * alpha);
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                        ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                                        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings;
    if (ImGui::Begin("##rl_startup_hint", nullptr, kFlags)) ImGui::TextUnformatted(text_.c_str());
    ImGui::End();
    ImGui::PopStyleVar();
    if (font != nullptr) ImGui::PopFont();
  }

 private:
  ImFont* (*pick_font_)(float);
  std::string text_;
  bool in_race_;
  double start_ = -1.0;
};

std::mutex g_mutex;
std::string g_next;   // Say's, until the next picture

}  // namespace

void Say(std::string text) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_next = std::move(text);
}

void ShowOnce(rex::ui::ImGuiDrawer* drawer, ImFont* (*pick_font)(float), int ini_trouble,
              const std::string& old_saves) {
  static bool done = false;
  if (drawer == nullptr) return;
  if (done) {
    std::string next;
    {
      std::lock_guard<std::mutex> lock(g_mutex);
      next.swap(g_next);
    }
    if (next.empty()) return;
    if (g_hint != nullptr) g_hint->Restart(std::move(next));
    else new Hint(drawer, pick_font, std::move(next), true);
    return;
  }
  done = true;
  std::string text;
  if (rex::cvar::GetFlagByName("show_startup_hints") != "false") {
    // The menu's shortcut is the library's. The others by the key each one is on
    // now; one with no key is left out.
    text = pmenu::shortcut_words() + " - Settings";
    const auto add = [&text](const char* bind, const char* what) {
      const std::string key = rex::cvar::GetFlagByName(bind);
      if (!key.empty()) text += "  |  " + key + " - " + what;
    };
    add("bind_fullscreen", "Fullscreen");
    add("bind_achievements", "Achievements");
  }
  if (ini_trouble > 0) {
    if (!text.empty()) text += "\n";
    text += "rally.ini: " + std::to_string(ini_trouble) + (ini_trouble == 1 ? " line was" : " lines were") +
            " not understood (the log says which)";
  }
  if (!old_saves.empty()) {
    if (!text.empty()) text += "\n";
    text += "Your earlier saves are still in " + old_saves + "\n(what to do: Settings, Debug, Old saves)";
  }
  if (text.empty()) return;
  REXLOG_WARN("start hint: {}", text);
  new Hint(drawer, pick_font, std::move(text), false);   // owns itself
}

void Shutdown() { delete g_hint; }

}  // namespace rl_start_hint
