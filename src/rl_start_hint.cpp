// The start-up line of keys, and the line for a race. See rl_start_hint.h.

#include "rl_start_hint.h"

#include <rex/cvar.h>
#include <rex/logging.h>

#include <mutex>
#include <string>
#include <utility>

namespace rl_start_hint {
namespace {

constexpr float kSeconds = 10.0f;

std::mutex g_mutex;
std::string g_next;   // Say's, until the next picture

std::string StartText(int ini_trouble, const std::string& old_saves) {
  std::string text;
  if (rex::cvar::GetFlagByName("show_startup_hints") != "false") {
    // Spaces that no line ends at: larger text is wrapped between two keys, not inside one.
    const auto together = [](const std::string& words) {
      std::string out;
      for (const char c : words) c == ' ' ? out += "\u00A0" : out += c;
      return out;
    };
    // The menu's shortcut is the library's. The others by the key each one is on
    // now; one with no key is left out.
    text = together(pmenu::shortcut_words() + " - Settings");
    const auto add = [&](const char* bind, const char* what) {
      const std::string key = rex::cvar::GetFlagByName(bind);
      if (key.empty()) return;
      text += "  |  " + together(key + " - " + what);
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
  return text;
}

}  // namespace

void Say(std::string text) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_next = std::move(text);
}

void Show(rl_menu::GameMenu& menu, int ini_trouble, const std::string& old_saves) {
  using pmenu::NoticeAt;
  static bool started = false;
  if (!std::exchange(started, true)) {
    if (const std::string text = StartText(ini_trouble, old_saves); !text.empty()) {
      REXLOG_WARN("start hint: {}", text);
      menu.NoticeIn(NoticeAt::TopCentre, "", text, {}, kSeconds);
    }
  }
  std::string next;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    next.swap(g_next);
  }
  if (next.empty()) return;
  // The menu's lock is taken here, after this file's own is let go.
  static int line = 0;
  if (!menu.NoticeText(line, "", next)) line = menu.NoticeIn(NoticeAt::BottomCentre, "", next, {}, kSeconds);
}

}  // namespace rl_start_hint
