// How bright the game finds its own picture.
//
// Every course has two sets of numbers for the last colour pass (how much the scene is
// lifted, how strong the glow is), one for dark places and one for bright ones, and the game
// fades between them by what it measures (read in the code and seen in runs, 2026-12-30):
//
//   sub_8260D6C8  the picture's last passes. In each view it draws one of eight ranges of
//                 brightness, a quarter of the picture's size each way, with an occlusion
//                 query round the draw. Three queries take turns for a view. It asks all
//                 three at every picture, keeps the last answer for a range where one is not
//                 ready, and makes a mean of the eight. It never waits for one.
//   sub_8268BE98  compares the mean with the course's two limits and fades.
//
// The queries go through two small functions of the game, which are hooked here. The GPU
// plugin answers all of them with 1000 pixels, so the mean never moved and the dark set stayed
// on a bright beach, whose sand went white. The renderer counts the pixels instead
// (RecordBrightness in rl_plume.cpp). Every other query (what the sun shows of itself, for
// one) keeps the plugin's answer: a true one would need a real occlusion query.
//
// RL_PLUME_NO_BRIGHTNESS_COUNT=1 gives all of them 1000 again, and RL_PLUME_LOG_BRIGHTNESS=1
// logs what is counted and what the game makes of it.

#include "rally_init.h"
#include "rl_guest_mem.h"
#include "rl_plume.h"

#include <rex/hook.h>
#include <rex/logging.h>

#include <bit>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace rl_brightness {
namespace {

// Four floats: where the view being drawn is in the picture, and its size, each 0 to 1.
constexpr uint32_t kViewRegion = 0x82CE4568u;
constexpr uint32_t kMean = 0x82CE3680u;    // the mean brightness of the first view; the second's is 60 bytes on
constexpr uint32_t kBlend = 0x82BD3950u;   // 0 the dark set .. 1 the bright one, and then the set it goes to

bool ReadFloats(const uint8_t* base, uint32_t ea, float* out, uint32_t count) {
    const uint8_t* p = rl_guest_mem::Resolve(base, ea, 4 * count);
    if (p == nullptr) return false;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t word;
        std::memcpy(&word, p + 4 * i, 4);
        out[i] = std::bit_cast<float>(std::byteswap(word));
    }
    return true;
}

// RL_PLUME_LOG_BRIGHTNESS=1: the means and the set, now and then and whenever the set changes.
void Log(const uint8_t* base) {
    static const bool on = std::getenv("RL_PLUME_LOG_BRIGHTNESS") != nullptr;
    if (!on) return;
    static uint32_t begun = 0;
    static float last_set = -1.0f;
    float first = 0.0f, second = 0.0f, blend[2] = {};
    if (!ReadFloats(base, kMean, &first, 1) || !ReadFloats(base, kMean + 60, &second, 1) || !ReadFloats(base, kBlend, blend, 2)) return;
    if (begun++ % 60 != 0 && blend[1] == last_set) return;
    last_set = blend[1];
    REXLOG_WARN("rl_brightness: mean {:.4f}, second view {:.4f}; set {:g}, blend {:.3f}", first, second, blend[1], blend[0]);
}

}  // namespace
}  // namespace rl_brightness

// Begin a query: its number.
REX_HOOK_RAW(sub_825C64B8) {
    float region[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    rl_brightness::ReadFloats(base, rl_brightness::kViewRegion, region, 4);
    rl_plume::QueryBegun(ctx.r3.u32, region);
    rl_brightness::Log(base);
    __imp__sub_825C64B8(ctx, base);
}

// Ask for a query's answer: its number, and where the pixels go. Returns whether there is one.
REX_HOOK_RAW(sub_825C63C8) {
    const uint32_t query = ctx.r3.u32, out = ctx.r4.u32;
    __imp__sub_825C63C8(ctx, base);
    if (ctx.r3.u32 == 0) return;
    uint32_t pixels = 0;
    switch (rl_plume::AnswerOf(query, pixels)) {
        case rl_plume::QueryAnswer::kNotCounted:
            break;
        case rl_plume::QueryAnswer::kNotYet:
            ctx.r3.u64 = 0;
            break;
        case rl_plume::QueryAnswer::kCounted: {
            const uint32_t word = std::byteswap(pixels);
            std::memcpy(base + out, &word, 4);
            break;
        }
    }
}
