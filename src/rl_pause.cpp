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

#include "rl_pause.h"

#include "rally_init.h"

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
    g_paused.store(false);
    if (g_audio_held) {
        if (rex::audio::AudioSystem* audio = g_audio.load()) audio->Resume();
        g_audio_held = false;
    }
    const double host_s = std::chrono::duration<double>(clock::now() - g_pause_host).count();
    REXLOG_WARN("rl_pause: resumed at {:.2f} s after {:.2f} s ({:.3f} s on the game's clock): {} pictures presented "
                "again, {} walks of the update list skipped, {} race steps dropped in {} calls of the race "
                "worker, {} pad reads answered at rest",
                SecondsSinceStart(), host_s, double(paused_us) * 1e-6, g_held_presents, g_update_lists_skipped.load(),
                g_steps_dropped.load(), g_worker_calls.load(), g_pad_reads.load());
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

void FilterPad(uint8_t* base, uint32_t state_ea) {
    if (!g_paused.load() || state_ea == 0) return;
    g_pad_reads.fetch_add(1);
    // X_INPUT_STATE: packet u32 @0, buttons u16 @4, triggers @6 @7, sticks s16 @8..15.
    std::memset(base + state_ea + 4, 0, 12);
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
