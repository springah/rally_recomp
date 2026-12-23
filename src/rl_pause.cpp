// SEGA Rally Online Arcade -- holding the game still (rl_pause.h says what and why).
//
// How the game runs (read from the recompiled code, checked with probes that
// logged threads, callers and task lists, 2026-12-22):
//   * The frame thread's loop (from 0x82783454) walks the top task list
//     0x8285D138 once a frame with sub_8267E160 (each active task's function).
//     Its tasks: the race's frame function (sub_826D5B58), the menus', title's
//     and demo's tasks, and the scene task (sub_826843D0: begin, the scene's own
//     draw lists, end, where the picture is resolved into one of two front
//     textures, and sub_825C3F50, present: D3DDevice_Swap of that texture, then
//     the index of the two flips). The boot and loading screens have loops of
//     their own (sub_826842A8 among them): a pause asked for then starts at the
//     first frame of the top list.
//   * The race world is moved on by the 16 ms ticker's thread (sub_826818F0),
//     which walks the list 0x8285D55C; the race's fixed-step worker
//     (sub_826D80C8) is in it, with its step counter (sub_82681310).
//   * The game times its frames and its menu timers (the title's wait before
//     the attract demo, about 20 s) with its QueryPerformanceCounter,
//     sub_821AFAD8; the race's frame function keeps its last call time at
//     `this` + 40 (microseconds, sub_825BC320).
//
// Paused, then:
//   * the top list is not walked: no task runs, so the game reads no pad and
//     changes nothing; the picture last presented is presented again instead
//     (HeldPresent). The swap waits for the game's presentation interval, so
//     the held pictures come at the game's own rate (60 a second in menus, 30
//     in a race) and the native renderer draws the overlay over each of them;
//   * the ticker's list is not walked: the race worker makes no step. Its
//     counter may find steps owed at its first call after the resume: one is
//     kept (it found one at most in every test);
//   * the race's frame function, at its first call after the resume, would
//     measure the whole pause as one step: given one 30 Hz frame instead;
//   * the sound worker is held (AudioSystem::Pause): the game is asked for no
//     sound, and the device plays silence;
//   * RL_TEST_PAUSE_CLOCK=1 also holds the game's QueryPerformanceCounter, so
//     its menu timers do not count the pause (without it the title went to
//     the attract demo one second after a 30 s pause).
//
// Input. What the game holds is read with XamInputGetState alone (through
// sub_824F4C70, and sub_824F4C68 which nothing calls directly). It has more input
// calls: XamInputGetCapabilities (sub_824F4C60: what kind of controller; no key or
// button in it), XamInputSetState (sub_824F4C80: rumble), XamInputGetKeystrokeEx
// (through sub_824F4D60 / sub_824F4D80, which nothing calls directly), and the
// force feedback calls XInputdFF*, which it looks up by number when it starts, so
// that no import shows them. No Hid* (keyboard or mouse) import. The SDK's
// keyboard driver turns the bound keys and mouse buttons into user 0's pad,
// merged with the real pads inside XamInputGetState, so FilterPad sees the
// keyboard too. The overlay, F4, F11 and the SDK's hotkeys read the keyboard
// on the host side, before any of this, and are not affected.
//   * paused: any pad read is answered at rest, any keystroke call drains the
//     SDK's queue and answers "none";
//   * resumed: the first keystroke call drains the queue again (what was typed
//     during the pause), and the release rule (rl_pause.h) keeps from the game
//     what is held at the resume and was not held before the pause, until it
//     is let go.

#include "rl_pause.h"

#include "rally_init.h"
#include "rl_wheel.h"

#include <ports_menu_rexglue/overlay_menu.h>  // InputClaimed

#include <rex/audio/audio_system.h>
#include <rex/hook.h>
#include <rex/logging.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rl_pause {
namespace {

using clock = std::chrono::steady_clock;
const clock::time_point g_process_start = clock::now();

std::atomic<bool> g_request{false};   // what Set asked for
std::atomic<bool> g_paused{false};    // in force (changed on the frame thread only)
std::atomic<rex::audio::AudioSystem*> g_audio{nullptr};
bool g_audio_held = false;            // frame thread

// The frame thread's own bookkeeping.
uint64_t g_frames = 0;                // frames run (sub_826843D0 calls)
uint64_t g_race_frame_at = ~0ull;     // the frame in which the race's frame function last ran
uint32_t g_race_this = 0;             // its `this` then
uint32_t g_race_this_at_pause = 0;    // the race's frame function ran in the frame before the pause
uint64_t g_pause_us = 0;              // the game's clock when the pause began
clock::time_point g_pause_host;
uint64_t g_held_presents = 0;

// RL_TEST_PAUSE_CLOCK=1: the game's QueryPerformanceCounter (sub_821AFAD8, the
// clock of its frame timing, menu timers and the race's millisecond clock) is
// held while paused and runs on afterwards less the time paused.
bool HoldClock() {
    static const bool on = [] {
        const char* v = std::getenv("RL_TEST_PAUSE_CLOCK");
        return v != nullptr && v[0] == '1';
    }();
    return on;
}
std::atomic<uint64_t> g_clock_offset{0};   // timebase ticks taken out
std::atomic<uint64_t> g_clock_held_at{0};  // raw ticks when the pause began; 0 = running
std::atomic<uint64_t> g_clock_reads_held{0};
std::atomic<uint64_t> g_scene_frames{0};   // the scene task's frames run (sub_826843D0)
thread_local bool t_in_held_step = false;
std::atomic<uint64_t> g_owed_us{0};   // to add to the race's "last call" time at its next call

// Counted while paused, said at the resume.
std::atomic<uint64_t> g_worker_calls{0}, g_steps_dropped{0}, g_pad_reads{0}, g_update_lists_skipped{0};
std::atomic<uint64_t> g_keystrokes_dropped{0};

// The release rule, one per user the game reads (0..3; any other index, 4).
std::mutex g_release_mutex;
ReleaseRule g_release[5];
std::atomic<bool> g_drain_keystrokes{false};   // the first keystroke call after a resume drains the queue
std::atomic<uint64_t> g_keystroke_calls{0};

bool ReleaseRuleOn() {
    static const bool on = [] {
        const char* v = std::getenv("RL_TEST_PAUSE_RELEASE");
        return !(v != nullptr && std::strcmp(v, "off") == 0);
    }();
    return on;
}
std::atomic<bool> g_trim_first_ticks{false};   // the race worker's first call after a resume

// The task lists not walked while paused: list address, caller, walks skipped.
struct SkippedList {
    std::atomic<uint32_t> list{0}, caller{0};
    std::atomic<uint64_t> count{0};
};
SkippedList g_skipped[8];
thread_local uint32_t t_list = 0;   // the list being walked on this thread (0: none)

// Each task list the first time it is walked (test switch only): what walks it.
void NoteWalkedList(uint32_t list, uint32_t caller, uint32_t outer) {
    static std::mutex m;
    static std::vector<uint32_t> seen;
    std::lock_guard<std::mutex> lock(m);
    for (uint32_t s : seen) {
        if (s == list) return;
    }
    seen.push_back(list);
    REXLOG_WARN("rl_pause: task list {:08X} first walked from {:08X} (inside list {:08X}) on thread {:04X}", list,
                caller, outer, std::hash<std::thread::id>{}(std::this_thread::get_id()) & 0xFFFF);
}

void NoteSkippedList(uint32_t list, uint32_t caller) {
    g_update_lists_skipped.fetch_add(1);
    for (SkippedList& s : g_skipped) {
        uint32_t expected = 0;
        if (s.list.load() == list || s.list.compare_exchange_strong(expected, list) || expected == list) {
            s.caller.store(caller);
            s.count.fetch_add(1);
            return;
        }
    }
}
std::atomic<int> g_log_steps_after_resume{0};

uint32_t LoadBE32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
void StoreBE32(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v >> 24);
    p[1] = uint8_t(v >> 16);
    p[2] = uint8_t(v >> 8);
    p[3] = uint8_t(v);
}
uint64_t LoadBE64(const uint8_t* p) { return (uint64_t(LoadBE32(p)) << 32) | LoadBE32(p + 4); }

// The game's own microsecond clock (sub_825BC320), called on a copy of the
// caller's registers: it only uses the stack below r1, as any callee would.
uint64_t GuestMicros(const PPCContext& ctx, uint8_t* base) {
    PPCContext scratch = ctx;
    sub_825BC320(scratch, base);
    return scratch.r3.u64;
}

double SecondsSinceStart() { return std::chrono::duration<double>(clock::now() - g_process_start).count(); }

bool TestSwitch() {
    static const bool on = std::getenv("RL_TEST_PAUSE") != nullptr;
    return on;
}

// RL_TEST_PAUSE=<start>,<length>[;<start>,<length>...], in seconds since the process started.
struct Window {
    double start, length;
};
const std::vector<Window>& TestWindows() {
    static const std::vector<Window> windows = [] {
        std::vector<Window> out;
        const char* p = std::getenv("RL_TEST_PAUSE");
        const std::string text = p != nullptr ? p : "";
        for (size_t at = 0; at < text.size();) {
            const size_t semi = std::min(text.find(';', at), text.size());
            const std::string item = text.substr(at, semi - at);
            double start = 0.0, length = 0.0;
            if (std::sscanf(item.c_str(), "%lf,%lf", &start, &length) == 2 && length > 0.0) {
                out.push_back({start, length});
            } else if (!item.empty()) {
                REXLOG_WARN("rl_pause: RL_TEST_PAUSE item '{}' not understood (start,length in seconds)", item);
            }
            at = semi + 1;
        }
        for (const Window& w : out) {
            REXLOG_WARN("rl_pause: test switch: paused from {:.1f} s to {:.1f} s after the process started", w.start,
                        w.start + w.length);
        }
        return out;
    }();
    return windows;
}

void RunTestSchedule() {
    const std::vector<Window>& windows = TestWindows();
    if (windows.empty()) return;
    static bool scheduled = false;
    const double t = SecondsSinceStart();
    bool want = false;
    for (const Window& w : windows) {
        if (t >= w.start && t < w.start + w.length) want = true;
    }
    if (want != scheduled) {
        scheduled = want;
        Set(want);
    }
}

bool KeepSound() {
    static const bool keep = [] {
        const char* v = std::getenv("RL_TEST_PAUSE_SOUND");
        return v != nullptr && std::strcmp(v, "keep") == 0;
    }();
    return keep;
}

void Begin(const PPCContext& ctx, uint8_t* base) {
    g_pause_us = GuestMicros(ctx, base);
    if (HoldClock()) {
        g_clock_reads_held = 0;
        g_clock_held_at.store(REX_QUERY_TIMEBASE());
    }
    g_pause_host = clock::now();
    g_race_this_at_pause = g_race_frame_at == g_frames ? g_race_this : 0;   // it ran in the last frame
    g_held_presents = 0;
    g_worker_calls = 0;
    g_steps_dropped = 0;
    g_pad_reads = 0;
    g_keystrokes_dropped = 0;
    g_update_lists_skipped = 0;
    for (SkippedList& s : g_skipped) {
        s.list = 0;
        s.caller = 0;
        s.count = 0;
    }
    g_owed_us = 0;
    g_paused.store(true);
    rex::audio::AudioSystem* audio = g_audio.load();
    if (audio != nullptr && !KeepSound()) {
        audio->Pause();
        g_audio_held = true;
    }
    if (g_race_this_at_pause != 0) {
        REXLOG_WARN("rl_pause: paused at {:.2f} s, in a race (its frame task {:08X}); sound {}", SecondsSinceStart(),
                    g_race_this_at_pause, g_audio_held ? "held" : "left running");
    } else {
        REXLOG_WARN("rl_pause: paused at {:.2f} s, not in a race; sound {}", SecondsSinceStart(),
                    g_audio_held ? "held" : "left running");
    }
}

void End(const PPCContext& ctx, uint8_t* base) {
    if (const uint64_t held_at = g_clock_held_at.load()) {
        const uint64_t now = REX_QUERY_TIMEBASE();
        g_clock_offset.fetch_add(now > held_at ? now - held_at : 0);
        g_clock_held_at.store(0);
        REXLOG_WARN("rl_pause: the game's clock was held ({} reads answered with the held time)",
                    g_clock_reads_held.load());
    }
    const uint64_t now_us = GuestMicros(ctx, base);
    const uint64_t paused_us = now_us > g_pause_us ? now_us - g_pause_us : 0;
    if (g_race_this_at_pause != 0) g_owed_us.store(paused_us);
    g_log_steps_after_resume.store(12);
    g_trim_first_ticks.store(true);
    if (ReleaseRuleOn()) {
        std::lock_guard<std::mutex> lock(g_release_mutex);
        for (ReleaseRule& r : g_release) r.Arm();
    } else {
        REXLOG_WARN("rl_pause: RL_TEST_PAUSE_RELEASE=off: what is held at the resume reaches the game at once");
    }
    g_drain_keystrokes.store(true);
    g_paused.store(false);
    if (g_audio_held) {
        if (rex::audio::AudioSystem* audio = g_audio.load()) audio->Resume();
        g_audio_held = false;
    }
    const double host_s = std::chrono::duration<double>(clock::now() - g_pause_host).count();
    REXLOG_WARN("rl_pause: resumed at {:.2f} s after {:.2f} s ({:.3f} s on the game's clock): {} pictures presented "
                "again, {} walks of the update list skipped, {} race steps dropped in {} calls of the race "
                "worker, {} pad reads answered at rest, {} keystrokes dropped ({} keystroke calls by the game "
                "so far)",
                SecondsSinceStart(), host_s, double(paused_us) * 1e-6, g_held_presents, g_update_lists_skipped.load(),
                g_steps_dropped.load(), g_worker_calls.load(), g_pad_reads.load(), g_keystrokes_dropped.load(),
                g_keystroke_calls.load());
    for (const SkippedList& s : g_skipped) {
        if (s.list.load() == 0) continue;
        REXLOG_WARN("rl_pause:   task list {:08X} (walked from {:08X}): {} walks skipped", s.list.load(),
                    s.caller.load(), s.count.load());
    }
}

// The picture last presented, presented again (see the top of the file).
// Addresses from sub_825C3F50: its flags at 0x82A20098 (+4: a frame was begun,
// +60: its picture was resolved), the front textures' index at 0x82A36930.
void HeldPresent(PPCContext& ctx, uint8_t* base) {
    uint8_t* flags = base + 0x82A20098u;
    uint8_t* index = base + 0x82A36930u;
    const uint32_t i = LoadBE32(index);
    if (i > 1) return;   // not a state this was written for: present nothing rather than something wrong
    StoreBE32(flags + 4, 1);
    StoreBE32(flags + 60, 1);
    StoreBE32(index, i ^ 1u);
    sub_825C3F50(ctx, base);
    if (++g_held_presents % 300 == 0) {
        REXLOG_WARN("rl_pause: still paused, {} pictures presented again, {} race worker calls", g_held_presents,
                    g_worker_calls.load());
    }
}

// One frame of the frame thread: its walk of the top task list (see the top of
// the file). The safe point: no task of the game is running.
void FrameWalk(PPCContext& ctx, uint8_t* base) {
    RunTestSchedule();
    const bool want = g_request.load();
    if (want != g_paused.load()) {
        if (want) {
            Begin(ctx, base);
        } else {
            End(ctx, base);
        }
    }
    // Before the game has presented anything there is no picture to hold.
    if (!g_paused.load() || g_scene_frames == 0) {
        ++g_frames;
        __imp__sub_8267E160(ctx, base);
        return;
    }
    t_in_held_step = true;
    HeldPresent(ctx, base);
    t_in_held_step = false;
}

}  // namespace

void Set(bool paused) { g_request.store(paused); }

bool Paused() { return g_paused.load(); }

void SetAudioSystem(rex::audio::AudioSystem* audio) { g_audio.store(audio); }

void AfterRaceTicks(uint8_t* acc) {
    const uint32_t used = LoadBE32(acc + 4), made = LoadBE32(acc + 8);
    if (g_paused.load()) {
        g_worker_calls.fetch_add(1);
        if (made != used) {
            g_steps_dropped.fetch_add(made - used);
            StoreBE32(acc + 4, made);
        }
        return;
    }
    // The worker was not woken while paused (its list was not walked), so its
    // counter finds the whole pause owed at its first call and keeps up to its
    // cap of steps: one is kept, the rest are dropped, as a resume is not late.
    if (g_trim_first_ticks.exchange(false) && made - used > 1) {
        REXLOG_WARN("rl_pause: the race worker's first call after the resume had {} steps owed; 1 kept",
                    made - used);
        StoreBE32(acc + 4, made - 1);
    }
    const uint32_t used_now = LoadBE32(acc + 4);
    int left = g_log_steps_after_resume.load();
    if (left > 0 && g_log_steps_after_resume.compare_exchange_strong(left, left - 1)) {
        REXLOG_WARN("rl_pause: race worker call {} after the resume: {} step(s) to run", 13 - left, made - used_now);
    }
}

uint32_t ReleaseRule::Held(const PadReading& r) {
    // XInput's own thresholds (XINPUT_GAMEPAD_TRIGGER_THRESHOLD and the two
    // sticks' dead zones).
    const auto out = [](int16_t x, int16_t y, int dead) { return std::abs(int(x)) > dead || std::abs(int(y)) > dead; };
    uint32_t held = r.buttons;
    if (r.left_trigger > 30) held |= kLeftTrigger;
    if (r.right_trigger > 30) held |= kRightTrigger;
    if (out(r.lx, r.ly, 7849)) held |= kLeftStick;
    if (out(r.rx, r.ry, 8689)) held |= kRightStick;
    return held;
}

void ReleaseRule::Arm() { armed_ = true; }
void ReleaseRule::AfterMenu() { after_menu_ = true; }

uint32_t ReleaseRule::Filter(PadReading& r, uint32_t user) {
    const uint32_t held = Held(r);
    if (after_menu_) {
        after_menu_ = armed_ = false;
        kept_ = held & 0xFFFFu;
        if (held != 0) {
            REXLOG_WARN("input: the settings menu has closed; user {} holds {:05X}, of which {:05X} is kept from the game "
                        "until let go",
                        user, held, kept_);
        }
    } else if (armed_) {
        armed_ = false;
        kept_ = held & ~seen_;
        if (held != 0) {
            REXLOG_WARN("rl_pause: release rule, user {}: held at the resume {:05X}, of which the game saw held before "
                        "the pause {:05X}; kept from the game until let go: {:05X}",
                        user, held, held & seen_, kept_);
        }
    } else if (kept_ != 0 && (kept_ & ~held) != 0) {
        REXLOG_WARN("rl_pause: release rule, user {}: {:05X} let go, it reaches the game again; still kept: {:05X}",
                    user, kept_ & ~held, kept_ & held);
    }
    kept_ &= held;
    if (kept_ != 0) {
        r.buttons = uint16_t(r.buttons & ~kept_);
        if (kept_ & kLeftTrigger) r.left_trigger = 0;
        if (kept_ & kRightTrigger) r.right_trigger = 0;
        if (kept_ & kLeftStick) r.lx = r.ly = 0;
        if (kept_ & kRightStick) r.rx = r.ry = 0;
    }
    seen_ = held & ~kept_;
    return kept_;
}

// RL_INPUT_LOG=1: one line whenever what the game is handed of a pad changes
// (what is held: buttons, triggers, sticks as one number, ReleaseRule's bits).
static void LogHanded(const uint8_t* pad, uint32_t user) {
    static const bool on = std::getenv("RL_INPUT_LOG") != nullptr;
    if (!on || user >= 4) return;
    const auto stick = [pad](int at) { return int16_t(uint16_t((pad[at] << 8) | pad[at + 1])); };
    PadReading r;
    r.buttons = uint16_t((pad[0] << 8) | pad[1]);
    r.left_trigger = pad[2];
    r.right_trigger = pad[3];
    r.lx = stick(4);
    r.ly = stick(6);
    r.rx = stick(8);
    r.ry = stick(10);
    static std::atomic<uint32_t> last[4];
    const uint32_t held = ReleaseRule::Held(r);
    if (last[user].exchange(held) != held) {
        REXLOG_WARN("input: the game is handed, user {}: {:05X} (LX {}, LY {})", user, held, r.lx, r.ly);
    }
}

static void FilterPadAt(uint8_t* pad, uint32_t user);

void FilterPad(uint8_t* base, uint32_t user, uint32_t state_ea) {
    if (state_ea == 0) return;
    // X_INPUT_STATE (big-endian): packet u32 @0, buttons u16 @4, triggers @6 @7, sticks s16 @8..15.
    uint8_t* pad = base + state_ea + 4;
    FilterPadAt(pad, user);
    LogHanded(pad, user);
}

static void FilterPadAt(uint8_t* pad, uint32_t user) {
    if (g_paused.load()) {
        g_pad_reads.fetch_add(1);
        std::memset(pad, 0, 12);
        return;
    }
    // The settings menu has the input. The SDK gives the game nothing from its
    // devices then; what a test script added after it stops here. This goes on
    // after the close until nothing but triggers is held, for a second at the
    // most. Then a button still held stays the menu's until it is let go (the SDK
    // does the same for real pads); triggers and sticks are the game's.
    static std::atomic<bool> menu_had_it{false};
    if (pmenu::rexglue::InputClaimed()) {
        menu_had_it.store(true);
        std::memset(pad, 0, 12);
        return;
    }
    if (menu_had_it.exchange(false)) {
        std::lock_guard<std::mutex> lock(g_release_mutex);
        for (ReleaseRule& r : g_release) r.AfterMenu();
    }
    const auto load16 = [](const uint8_t* p) { return uint16_t((p[0] << 8) | p[1]); };
    const auto store16 = [](uint8_t* p, uint16_t v) {
        p[0] = uint8_t(v >> 8);
        p[1] = uint8_t(v);
    };
    PadReading r;
    r.buttons = load16(pad);
    r.left_trigger = pad[2];
    r.right_trigger = pad[3];
    r.lx = int16_t(load16(pad + 4));
    r.ly = int16_t(load16(pad + 6));
    r.rx = int16_t(load16(pad + 8));
    r.ry = int16_t(load16(pad + 10));
    uint32_t kept;
    {
        std::lock_guard<std::mutex> lock(g_release_mutex);
        kept = g_release[user < 4 ? user : 4].Filter(r, user);
    }
    if (kept == 0) return;
    store16(pad, r.buttons);
    pad[2] = r.left_trigger;
    pad[3] = r.right_trigger;
    store16(pad + 4, uint16_t(r.lx));
    store16(pad + 6, uint16_t(r.ly));
    store16(pad + 8, uint16_t(r.rx));
    store16(pad + 10, uint16_t(r.ry));
}

bool DropKeystrokes() {
    const uint64_t calls = g_keystroke_calls.fetch_add(1);
    if (calls == 0) REXLOG_WARN("rl_pause: the game asked for a keystroke (XInputGetKeystroke) for the first time");
    if (g_paused.load()) return true;
    if (pmenu::rexglue::InputClaimed()) {   // the settings menu has the input
        g_drain_keystrokes.store(true);
        return true;
    }
    return g_drain_keystrokes.exchange(false);
}

static void NoteKeystrokeDropped() { g_keystrokes_dropped.fetch_add(1); }

// The game's XInputGetKeystroke(Ex) wrappers, paused or just resumed: the SDK's
// queue (the keyboard driver queues a key-down and a key-up for each bound key
// pressed, whether the game reads them or not) is read to the end and dropped,
// and the game is told there is none.
static void KeystrokeCall(PPCContext& ctx, uint8_t* base, void (*call)(PPCContext&, uint8_t*)) {
    if (!DropKeystrokes()) {
        call(ctx, base);
        return;
    }
    const uint64_t r3 = ctx.r3.u64, r4 = ctx.r4.u64, r5 = ctx.r5.u64;
    uint32_t result = 0x10D2;   // X_ERROR_EMPTY
    for (int i = 0; i < 64; ++i) {
        ctx.r3.u64 = r3;
        ctx.r4.u64 = r4;
        ctx.r5.u64 = r5;
        call(ctx, base);
        if (ctx.r3.u32 != 0) {   // X_ERROR_EMPTY, or no device: the queue is empty
            result = ctx.r3.u32;
            break;
        }
        NoteKeystrokeDropped();
    }
    ctx.r3.u64 = result;
}

}  // namespace rl_pause

// The game's QueryPerformanceCounter (mftb, stored at r3): with
// RL_TEST_PAUSE_CLOCK=1, held while paused and less the time paused after.
REX_HOOK_RAW(sub_821AFAD8) {
    using namespace rl_pause;
    const uint32_t out = ctx.r3.u32;
    __imp__sub_821AFAD8(ctx, base);
    if (!HoldClock()) return;
    const uint64_t held_at = g_clock_held_at.load();
    const uint64_t offset = g_clock_offset.load();
    if (held_at == 0 && offset == 0) return;
    uint64_t v = LoadBE64(base + out);
    if (held_at != 0 && v > held_at) {
        v = held_at;
        g_clock_reads_held.fetch_add(1);
    }
    v -= offset;
    StoreBE32(base + out, uint32_t(v >> 32));
    StoreBE32(base + out + 4, uint32_t(v));
}

// The game's other calls that read keys or buttons, besides XInputGetState
// (sub_824F4C70, hooked in rl_autopilot.cpp). None of these three has a direct
// caller in the game's code (searched 2026-12-22); they are covered in case one is
// reached through a pointer. (The capabilities and rumble calls do have callers;
// nothing that is held comes through them.) XInputGetState with flags:
// `b XamInputGetState` (user r3, flags r4, state r5); it answered (r3 == 0): paused,
// a pad at rest; then the release rule.
REX_HOOK_RAW(sub_824F4C68) {
    const uint32_t user = ctx.r3.u32, state_ea = ctx.r5.u32;
    __imp__sub_824F4C68(ctx, base);
    rl_wheel::AfterGetState(ctx, base, user, state_ea);
    if (ctx.r3.u32 == 0) rl_pause::FilterPad(base, user, state_ea);
}
// XInputGetKeystrokeEx(&user, flags, keystroke) and XInputGetKeystroke(user, flags, keystroke).
REX_HOOK_RAW(sub_824F4D60) { rl_pause::KeystrokeCall(ctx, base, __imp__sub_824F4D60); }
REX_HOOK_RAW(sub_824F4D80) { rl_pause::KeystrokeCall(ctx, base, __imp__sub_824F4D80); }

// The scene task's frame (begin, its own draw lists, end, present): counted, so
// that a pause before the first picture holds nothing.
REX_HOOK_RAW(sub_826843D0) {
    ++rl_pause::g_scene_frames;
    __imp__sub_826843D0(ctx, base);
}

// The game's task-list walker (sub_8267E160: every active task's function).
//   0x8285D138, walked by the frame thread's loop (from 0x82783454): the top
//     list of a frame. Its tasks are the race's frame function (sub_826D5B58),
//     the scene task (sub_826843D0, which walks the scene's own draw lists and
//     presents) and the menus' and demo's tasks. Paused, it is not walked: the
//     last picture is presented instead (FrameWalk).
//   0x8285D55C, walked by the 16 ms ticker's loop (sub_826818F0): the race's
//     fixed-step worker (sub_826D80C8) is in it. Paused, it is not walked.
// Measured 2026-12-22: holding the scene task alone left the race's frame
// function running, and about 22 s into a pause the game crashed in
// sub_826BD9E8 (called only from it); not walking any list at all hung the
// frame thread (nothing presented, the pause never ended).
REX_HOOK_RAW(sub_8267E160) {
    if (ctx.r3.u32 == 0x8285D138u) {
        rl_pause::FrameWalk(ctx, base);
        return;
    }
    if (rl_pause::Paused() && ctx.r3.u32 == 0x8285D55Cu) {
        rl_pause::NoteSkippedList(ctx.r3.u32, uint32_t(ctx.lr));
        return;
    }
    const uint32_t outer = rl_pause::t_list;
    rl_pause::t_list = ctx.r3.u32;
    if (rl_pause::TestSwitch()) rl_pause::NoteWalkedList(ctx.r3.u32, uint32_t(ctx.lr), outer);
    __imp__sub_8267E160(ctx, base);
    rl_pause::t_list = outer;
}

// The race's frame function: remembered (is a race running?) and, on its first
// call after a resume, given a step of one frame instead of the pause.
REX_HOOK_RAW(sub_826D5B58) {
    using namespace rl_pause;
    // Its first call after a resume would measure the whole pause as one step:
    // its "last call" time (`this` + 40, microseconds) is moved to one 30 Hz
    // frame ago instead. (An earlier trial added the paused time blindly while
    // this function was still running during the pause, and made the step
    // negative: so it is only moved when the step is long, and never forward
    // of now.)
    if (g_owed_us.load() != 0 && ctx.r3.u32 == g_race_this_at_pause) {
        g_owed_us.store(0);
        uint8_t* last = base + ctx.r3.u32 + 40;
        const uint64_t before = LoadBE64(last);
        const uint64_t now_us = GuestMicros(ctx, base);
        const double step = now_us >= before ? double(now_us - before) * 1e-6 : -double(before - now_us) * 1e-6;
        if (step > 0.1) {
            const uint64_t moved = now_us - 33333;
            StoreBE32(last, uint32_t(moved >> 32));
            StoreBE32(last + 4, uint32_t(moved));
            REXLOG_WARN("rl_pause: the race's first frame after the resume would have measured a step of {:.3f} s; "
                        "given 0.033 s",
                        step);
        } else {
            REXLOG_WARN("rl_pause: the race's first frame after the resume measures a step of {:.3f} s", step);
        }
    }
    {
        static std::atomic<uint32_t> said_list{0};
        if (TestSwitch() && said_list.fetch_add(1) < 2) {
            REXLOG_WARN("rl_pause: the race's frame function is walked in task list {:08X} (this {:08X})", t_list,
                        ctx.r3.u32);
        }
    }
    if (g_paused.load()) {
        static std::atomic<uint32_t> said{0};
        if (said.fetch_add(1) < 5) {
            REXLOG_WARN("rl_pause: the race's frame function runs while paused (this {:08X}, lr {:08X}, task list "
                        "{:08X}, in the held frame step: {})",
                        ctx.r3.u32, uint32_t(ctx.lr), t_list, t_in_held_step);
        }
    }
    g_race_this = ctx.r3.u32;
    g_race_frame_at = g_frames;
    __imp__sub_826D5B58(ctx, base);
}
