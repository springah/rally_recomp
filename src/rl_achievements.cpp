// The game's achievements. See rl_achievements.h.

#include "rl_achievements.h"

#include <rex/logging.h>
#include <rex/system/kernel_state.h>

#include <chrono>
#include <cstdlib>
#include <mutex>
#include <utility>

namespace rl_achievements {
namespace {

rex::system::KernelState* g_kernel = nullptr;   // set and cleared while no game runs
rex::system::AchievementListenerHandle g_listener = 0;

std::mutex g_mutex;
std::vector<rex::system::AchievementEvent> g_unlocked;   // from the game's threads

void RunTest() {
  using clock = std::chrono::steady_clock;
  static const double at = [] {
    const char* v = std::getenv("RL_TEST_ACHIEVEMENTS");
    return v != nullptr ? std::atof(v) : 0.0;
  }();
  static bool done = at <= 0.0;
  if (done) return;
  static const clock::time_point first = clock::now();
  if (std::chrono::duration<double>(clock::now() - first).count() < at) return;
  done = true;
  rex::system::AchievementManager& manager = g_kernel->achievements();
  const std::vector<rex::system::AchievementInfo> all = manager.ListAchievements();
  REXLOG_WARN("achievements: RL_TEST_ACHIEVEMENTS: {} in the list (nothing is unlocked by this)", all.size());
  for (const rex::system::AchievementInfo& a : all) {
    const bool unlocked = manager.IsUnlocked(a.id);
    REXLOG_WARN("achievements:   {:>3}  {:>3}G  {}  \"{}\": {}", a.id, a.gamerscore, unlocked ? "unlocked" : "locked  ",
                a.label, unlocked ? a.description : a.unachieved_description);
  }
  if (!all.empty()) manager.ShowAchievementNotification(all.front().id);
}

}  // namespace

void Attach(rex::system::KernelState* kernel, ListScreen open) {
  if (kernel == nullptr) return;
  g_kernel = kernel;
  g_listener = kernel->achievements().RegisterNotificationCallback([](const rex::system::AchievementEvent& event) {
    REXLOG_WARN("achievements: \"{}\": the notice is due", event.achievement.label);
    std::lock_guard<std::mutex> lock(g_mutex);
    g_unlocked.push_back(event);
  });
  kernel->set_show_achievements_ui(
      [open = std::move(open)](uint32_t, std::function<void()> on_closed) { return open(std::move(on_closed)); });
}

std::vector<rex::system::AchievementEvent> TakeUnlocked() {
  if (g_kernel != nullptr) RunTest();
  std::vector<rex::system::AchievementEvent> unlocked;
  std::lock_guard<std::mutex> lock(g_mutex);
  unlocked.swap(g_unlocked);
  return unlocked;
}

void Detach() {
  if (g_kernel == nullptr) return;
  g_kernel->achievements().UnregisterCallback(g_listener);
  g_kernel->set_show_achievements_ui({});
  g_kernel = nullptr;
}

}  // namespace rl_achievements
