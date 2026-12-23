// SEGA Rally Online Arcade -- the steering wheel's rows (rl_menu_wheel.h).

#include "rl_menu_wheel.h"

#include "rl_settings.h"
#include "rl_wheel.h"

#include <memory>
#include <string>
#include <utility>

namespace rl_menu {
namespace {

using pmenu::Row;

// The force of a race is this game's whole steering force and its direction is
// known from reading alone: tried in this order, and held to a quarter of the
// wheel's force (rl_wheel::SetChecked) until the player says that it was right.
std::vector<Row> FirstRaceRows(pmenu::Menu* menu) {
  std::vector<Row> rows;
  const auto step = [&rows](const char* label, const char* text, const char* help) {
    rows.push_back(Row::text(label, [text] { return std::string(text); }));
    rows.back().help = help;
    rows.back().takes_cursor = true;   // the cursor starts here, not on the last row
  };
  step("1  Get ready", "Wheel fixed, Strength 20 %",
       "Hands on the rim but clear of the spokes. Know where the wheel's power switch or plug is.");
  step("2  Test the forces: Push left", "The rim turns left", "The page before this one, Test the forces.");
  step("3  Test the forces: Push right", "The rim turns right",
       "Both the wrong way round? Please report it. Then, at Strength 10 %, switch on Reverse the forces and start again.");
  step("4  Race at 30 mph, a steady curve", "The rim pulls back to straight",
       "Foot on the accelerator, hold a gentle curve for two seconds. Short tugs as you change direction are normal.");
  step("     It pulls further into the curve?", "Brake, pause, stop here",
       "That is the wrong direction: the rim wants to turn further by itself, more so the faster you go. Please report it.");
  step("5  Pause in a curve, then quit in one", "The rim goes free each time", "Quit with the window's close button.");
  const bool checked = rl_wheel::Checked();
  rows.push_back(Row::open_page("6  All of this was right", [menu, checked]() -> std::unique_ptr<pmenu::Page> {
    const auto set = [menu](std::string value) {
      return [menu, value] {
        if (menu != nullptr && menu->model().set("wheel_checked", value)) menu->log("set wheel_checked = " + value);
      };
    };
    if (checked) {
      return std::make_unique<pmenu::AskPage>(
          "All of this was right", "You said yes for this wheel, as its forces go now. Take it back? A race is held to 25 % of its force then.",
          std::vector<pmenu::AskButton>{{"Leave it"}, {"Take it back", set("false")}});
    }
    return std::make_unique<pmenu::AskPage>(
        "All of this was right?",
        "Did Push left turn the rim left and Push right turn it right, and did the rim pull back to straight in a steady "
        "curve at 30 mph or more?\nA race may then use more than 25 % of the wheel's force, up to Strength. It counts for "
        "this wheel and this direction only.",
        std::vector<pmenu::AskButton>{{"No, not yet"}, {"Yes, all of it", set(rl_wheel::ThisWheel())}});
  }));
  Row& row = rows.back();
  row.enabled = [checked] { return checked || rl_wheel::PushesPlayed(); };
  row.value = [checked] {
    return std::string(checked ? "Yes, for this wheel" : rl_wheel::PushesPlayed() ? "Not yet" : "After 2 and 3");
  };
  row.help = "Asks first. It can be chosen once both pushes were played with this wheel since the game started.";
  return rows;
}

}  // namespace

// What this game does with a wheel and its force is in rl_wheel.cpp. It sends one
// constant force that holds everything, the pull to the middle too, and no spring,
// friction or inertia: so the rows that change only those are not shown.
pmenu::rexglue::WheelHost WheelRows(std::function<rex::input::InputSystem*()> input, pmenu::Menu* menu) {
  pmenu::rexglue::WheelHost wheel;
  wheel.input = std::move(input);
  wheel.ini_name = "rally.ini";
  // The settings screen before this one kept them above the first section.
  wheel.drop_old_top_lines = true;
  wheel.effects_used = {"constant force"};
  wheel.rows["wheel_enabled"] = {
      "", "In a race a wheel you turn steers, and the gamepad does not. Off = the wheel is left alone."};
  wheel.rows["wheel_light_steering"].hidden = true;
  wheel.rows["wheel_centring"].hidden = true;   // and the spring test with it
  wheel.rows["wheel_dead_zone"].hidden = true;
  wheel.rows["wheel_strength"] = {
      "",
      "Go up in small steps. A race is held to 25 % of the wheel's force until Before the first race is done; the test pushes "
      "are not.",
      "20"};
  wheel.rows["wheel_flip_push"] = {
      "Reverse the forces",
      "If the rim pulls away from the middle, stop and please report it. Then try this, at Strength 10 %. It turns every force "
      "around."};
  // (In a race; in the menus they are A, B ... as on a pad.)
  wheel.buttons["a"] = {"A (accelerate)"};
  wheel.buttons["b"] = {"B (handbrake)"};
  wheel.buttons["x"] = {"X (brake)"};
  wheel.buttons["y"] = {"Y (camera)"};
  wheel.buttons["start"] = {"Start (pause)"};
  wheel.buttons["back"] = {"Back (driver names)"};
  wheel.buttons["lb"] = {"LB (gear down)"};
  wheel.buttons["rb"] = {"RB (gear up)"};
  wheel.buttons["up"] = {"D-pad up (look back)", "The wheel's own D-pad works without this."};
  for (const char* gear : {"gear1", "gear2", "gear3", "gear4", "gear5", "gear6"})
    wheel.buttons[gear].help = "For a shifter with a place for each gear. It counts with the manual gearbox.";
  // Neither does anything in this game.
  wheel.buttons["ls"].hidden = true;
  wheel.buttons["rs"].hidden = true;
  wheel.more_rows = [menu] {
    std::vector<Row> rows;
    rows.push_back(Row::open_page("Before the first race", [menu] {
      return std::make_unique<pmenu::RowsPage>("Before the first race", [menu] { return FirstRaceRows(menu); });
    }));
    rows.back().help = "What to try first with a force feedback wheel, in order. Nobody has tried this game with one yet.";
    return rows;
  };
  return wheel;
}

std::vector<pmenu::rexglue::HostSetting> GameWheelSettings(const pmenu::rexglue::WheelHost& wheel) {
  std::vector<pmenu::rexglue::HostSetting> all = pmenu::rexglue::WheelSettings(wheel);
  // The wheel and direction it was said for (rl_wheel::ThisWheel), or false. No row of
  // its own: "Before the first race" asks for it.
  pmenu::Setting s = pmenu::rexglue::Pick(
      pmenu::rexglue::Base("wheel_checked", "All of this was right", "", "Wheel", "force_feedback_checked"),
      {{"false", "No"}}, "false");
  s.keep_unlisted = true;
  s.apply = [](const std::string& v) {
    rl_settings::InForce().wheel_checked = v;
    rl_wheel::SetChecked(v);
  };
  all.push_back({std::move(s), [] { return rl_settings::InForce().wheel_checked; }, nullptr});
  return all;
}

}  // namespace rl_menu
