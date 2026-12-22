// RL_PACING_LOG=1: what the game asks of the system's sleeps and timers, and
// what it gets. A game that steps its world from a sleep or a periodic timer
// runs slow when the host gives it longer waits than it asked for.
//
// sub_821BB3F0 is the game's SleepEx (milliseconds, alertable), which calls
// KeDelayExecutionThread; sub_821A4058 is its SetWaitableTimer (handle, due
// time, period in ms, ...), which calls NtSetTimerEx.

#include "rl_timing_probe.h"

#include "rally_init.h"
#include "rl_pause.h"

#include <rex/hook.h>
#include <rex/logging.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>

namespace {

bool On() {
    static const bool on = std::getenv("RL_PACING_LOG") != nullptr;
    return on;
}

struct Asked {
    uint64_t calls = 0;
    double took_ms = 0.0;
};
std::mutex g_mutex;
std::map<uint32_t, Asked> g_sleeps;   // by the milliseconds asked for
std::chrono::steady_clock::time_point g_last_report = std::chrono::steady_clock::now();

void Note(uint32_t asked_ms, double took_ms) {
    std::lock_guard<std::mutex> lock(g_mutex);
    Asked& a = g_sleeps[asked_ms];
    a.calls += 1;
    a.took_ms += took_ms;
    const auto now = std::chrono::steady_clock::now();
    if (now - g_last_report < std::chrono::seconds(5)) return;
    g_last_report = now;
    std::string text;
    for (const auto& [ms, v] : g_sleeps) {
        text += fmt::format(" [{} ms asked: {} calls, {:.2f} ms each]", ms, v.calls, v.took_ms / double(v.calls));
    }
    REXLOG_WARN("rl_timing: sleeps in the last 5 s:{}", text);
    g_sleeps.clear();
}

}  // namespace

namespace rl_timing {

HookTime::HookTime() : start_(On() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{}) {}

HookTime::~HookTime() {
    if (!On()) return;
    // One thread: the game's, which presents.
    static int calls = 0, over = 0;
    static double sum = 0.0, longest = 0.0;
    static std::chrono::steady_clock::time_point reported = start_;
    const auto now = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(now - start_).count();
    ++calls;
    sum += ms;
    longest = std::max(longest, ms);
    over += ms > 1.0 ? 1 : 0;
    if (now - reported < std::chrono::seconds(5)) return;
    REXLOG_WARN("rl_timing: the overlay's hook in the last 5 s: {} calls, {:.4f} ms each, the longest {:.3f} ms, {} over 1 ms",
                calls, sum / calls, longest, over);
    reported = now;
    calls = over = 0;
    sum = longest = 0.0;
}

}  // namespace rl_timing

REX_HOOK_RAW(sub_821BB3F0) {
    if (!On()) {
        __imp__sub_821BB3F0(ctx, base);
        return;
    }
    const uint32_t asked = ctx.r3.u32;
    const auto t0 = std::chrono::steady_clock::now();
    __imp__sub_821BB3F0(ctx, base);
    Note(asked, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
}

REX_HOOK_RAW(sub_821A4058) {
    if (On()) {
        REXLOG_WARN("rl_timing: the game sets a timer: handle {:08X}, period {} ms, completion routine {:08X}, on the "
                    "thread whose stack is at {:08X}",
                    ctx.r3.u32, ctx.r5.u32, ctx.r6.u32, ctx.r1.u32);
    }
    __imp__sub_821A4058(ctx, base);
}

// The game's frame update, sub_826D5B58, measures its step in real time
// (microseconds from the time base, times 1e-6), then reads a factor from
// sub_826C1DF0, hands it to sub_826BE598, and passes a step on to sub_826C0F00,
// which updates every entity. These say what those values are.
namespace {
struct Seen {
    uint64_t calls = 0;
    double sum = 0.0, lo = 1e30, hi = -1e30;
    std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
};
void NoteValue(const char* what, Seen& seen, double value) {
    std::lock_guard<std::mutex> lock(g_mutex);
    seen.calls += 1;
    seen.sum += value;
    seen.lo = std::min(seen.lo, value);
    seen.hi = std::max(seen.hi, value);
    const auto now = std::chrono::steady_clock::now();
    if (now - seen.last < std::chrono::seconds(5)) return;
    const double seconds = std::chrono::duration<double>(now - seen.last).count();
    REXLOG_WARN("rl_timing: {}: {:.1f} calls a second, value mean {:.6f}, least {:.6f}, most {:.6f}, sum a second {:.4f}",
                what, double(seen.calls) / seconds, seen.sum / double(seen.calls), seen.lo, seen.hi, seen.sum / seconds);
    seen = Seen();
}
Seen g_factor, g_factor_set, g_entity_step;
}  // namespace

REX_HOOK_RAW(sub_826C1DF0) {
    __imp__sub_826C1DF0(ctx, base);
    if (On()) NoteValue("the factor read (sub_826C1DF0)", g_factor, ctx.f1.f64);
}

REX_HOOK_RAW(sub_826BE598) {
    if (On()) NoteValue("the factor set (sub_826BE598)", g_factor_set, ctx.f1.f64);
    __imp__sub_826BE598(ctx, base);
}

REX_HOOK_RAW(sub_826C0F00) {
    if (On()) NoteValue("the step given to the entities (sub_826C0F00)", g_entity_step, ctx.f1.f64);
    __imp__sub_826C0F00(ctx, base);
}

// The completion routine of the game's 16 ms repeating timer (it sets the event
// the fixed-step updater waits for): how often the host really fires it.
namespace {
Seen g_timer_fired;
}

REX_HOOK_RAW(sub_8279EFD8) {
    if (On()) {
        static std::atomic<uint32_t> said{0};
        if (said.fetch_add(1) < 3) REXLOG_WARN("rl_timing: the timer's routine runs on the thread whose stack is at {:08X}", ctx.r1.u32);
        NoteValue("the 16 ms timer fired (sub_8279EFD8)", g_timer_fired, 0.016);
    }
    __imp__sub_8279EFD8(ctx, base);
}

// Who steps the entities with the fixed 0.016 s, and how often the loops around
// it turn: sub_826C0F00 is reached from the frame update (sub_826D5B58) with a
// measured step, and from sub_826C22D0 (called by sub_826C7E98) and
// sub_826D7AD0 (called by sub_826D80C8) with fixed ones. sub_826D03C8 is one
// turn of the game thread's loop, which sleeps 20 ms a turn.
namespace {
Seen g_c22d0, g_d7ad0, g_c7e98, g_d80c8, g_d03c8;
}

REX_HOOK_RAW(sub_826C22D0) {
    if (On()) NoteValue("sub_826C22D0 (a fixed-step caller), its step", g_c22d0, ctx.f1.f64);
    __imp__sub_826C22D0(ctx, base);
}
REX_HOOK_RAW(sub_826D7AD0) {
    if (On()) NoteValue("sub_826D7AD0 (a fixed-step caller), its step", g_d7ad0, ctx.f1.f64);
    __imp__sub_826D7AD0(ctx, base);
}
REX_HOOK_RAW(sub_826C7E98) {
    if (On()) NoteValue("sub_826C7E98 (calls sub_826C22D0)", g_c7e98, 1.0);
    __imp__sub_826C7E98(ctx, base);
}
REX_HOOK_RAW(sub_826D80C8) {
    if (On()) NoteValue("sub_826D80C8 (calls sub_826D7AD0)", g_d80c8, 1.0);
    __imp__sub_826D80C8(ctx, base);
}
REX_HOOK_RAW(sub_826D03C8) {
    if (On()) NoteValue("sub_826D03C8 (a turn of the game thread's loop)", g_d03c8, 1.0);
    __imp__sub_826D03C8(ctx, base);
}

// The fixed-step accumulator (sub_82681310, `this` in r3, "now" in ms in r4):
// period at +0, ticks used at +4, ticks made at +8, the most ticks it lets
// wait at +32. When more than that wait, it keeps one and throws the rest
// away: those are game steps that never run. Counted here over 5 seconds.
namespace {
uint32_t ProbeBE32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
struct Ticks {
    uint64_t calls = 0, made = 0, dropped = 0, calls_with_none = 0;
    uint32_t most_waiting = 0, cap = 0, period = 0, largest_gap_ms = 0;
};
std::map<uint32_t, Ticks> g_ticks;   // by accumulator address
std::chrono::steady_clock::time_point g_ticks_report = std::chrono::steady_clock::now();
}  // namespace

REX_HOOK_RAW(sub_82681310) {
    // The race's fixed-step worker (the call at 0x826D80F0): the game lets one
    // step wait and throws the rest away. Its timer wakes a fraction of a
    // millisecond early or late here, and the time it counts is in whole
    // milliseconds, so a wake that is a hair early makes no step and the next
    // one owes two, of which one was thrown away: 3 to 6 steps in a hundred,
    // more at a high frame rate, and the race clock ran that much slow. Three
    // may wait now, so a step that was only late is still made; a long stall
    // still loses the rest, as the game intends. RL_TICK_CAP=1 is the game's own.
    static const uint32_t tick_cap = [] {
        const char* p = std::getenv("RL_TICK_CAP");
        const uint32_t n = p != nullptr ? uint32_t(std::strtoul(p, nullptr, 10)) : 3u;
        return n >= 1 && n <= 8 ? n : 3u;
    }();
    const bool race_worker = static_cast<uint32_t>(ctx.lr) == 0x826D80F4;
    if (tick_cap != 1 && race_worker) {
        uint8_t* cap = base + ctx.r3.u32 + 32;
        if (cap[0] == 0 && cap[1] == 0 && cap[2] == 0 && cap[3] == 1) cap[3] = uint8_t(tick_cap);
    }
    if (!On()) {
        uint8_t* acc = base + ctx.r3.u32;
        __imp__sub_82681310(ctx, base);
        // Paused (rl_pause.h): the steps just made are dropped.
        if (race_worker) rl_pause::AfterRaceTicks(acc);
        return;
    }
    const uint32_t acc = ctx.r3.u32;
    const uint8_t* p = base + acc;
    const uint32_t used_before = ProbeBE32(p + 4), made_before = ProbeBE32(p + 8);
    const uint32_t last_now = ProbeBE32(p + 20);   // the low word of the 64-bit time at +16
    const uint32_t now = static_cast<uint32_t>(ctx.r4.u64);
    __imp__sub_82681310(ctx, base);
    if (race_worker) rl_pause::AfterRaceTicks(base + acc);
    const uint32_t used_after = ProbeBE32(p + 4), made_after = ProbeBE32(p + 8);
    std::lock_guard<std::mutex> lock(g_mutex);
    Ticks& t = g_ticks[acc];
    t.calls += 1;
    t.period = ProbeBE32(p + 0);
    t.cap = ProbeBE32(p + 32);
    t.made += made_after - made_before;
    t.dropped += used_after - used_before;   // the routine itself only moves "used" when it throws ticks away
    if (made_after == made_before) t.calls_with_none += 1;
    t.most_waiting = std::max(t.most_waiting, made_after - used_before);
    t.largest_gap_ms = std::max(t.largest_gap_ms, now - last_now);
    const auto host_now = std::chrono::steady_clock::now();
    if (host_now - g_ticks_report < std::chrono::seconds(5)) return;
    g_ticks_report = host_now;
    for (const auto& [address, v] : g_ticks) {
        REXLOG_WARN("rl_timing: accumulator {:08X} in the last 5 s: period {} ms, cap {}, {} calls ({} made no tick), "
                    "{} ticks made, {} thrown away, most waiting at once {}, longest gap between calls {} ms",
                    address, v.period, v.cap, v.calls, v.calls_with_none, v.made, v.dropped, v.most_waiting,
                    v.largest_gap_ms);
    }
    g_ticks.clear();
}
