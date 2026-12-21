// SEGA Rally Online Arcade -- a silent audio back end, and the shipping one that
// falls back to it when no sound device opens. Ported from daytona_recomp's
// src/dt_null_audio.h; the cause is in the shared SDK, so this port has it too.
//
// NOT the SDK's rex::audio::nop::NopAudioSystem. That one's CreateDriver returns
// X_STATUS_NOT_IMPLEMENTED and its DestroyDriver calls assert_always(), so it
// reports FAILURE to the guest, exactly like a missing audio device; Daytona
// treats that as fatal (KeBugCheckEx). Whether Rally does has not been tried:
// the PC this was written on always had a device. It is built for tool / trace-player use
// where audio is never requested.
//
// This one succeeds, drains every submitted frame, and paces the guest's audio
// thread off a timer so the submit loop advances at roughly the real rate rather
// than free-running.
//
// SDL's own `dummy` target would have been simpler, but the vendored SDL3 build
// has no dummy audio backend compiled in ("Audio target 'dummy' not available").
#pragma once

#include <rex/system/xtypes.h>

#include <rex/audio/audio_driver.h>
#include <rex/audio/audio_system.h>

namespace rl_null_audio {

// X_STATUS lives in namespace rex, and the X_STATUS_* constants are macros that
// expand to ((X_STATUS)N). The SDK audio classes resolve it by enclosing-namespace
// lookup because they sit inside rex::audio; this namespace does not, so alias it
// or the macros fail to compile here.
using X_STATUS = rex::X_STATUS;

// Silent from the start: RL_NOAUDIO=1, for unattended runs.
class NullAudioSystem : public rex::audio::AudioSystem {
 public:
  explicit NullAudioSystem(rex::runtime::FunctionDispatcher* function_dispatcher);
  ~NullAudioSystem() override;

  static bool IsAvailable() { return true; }
  static std::unique_ptr<rex::audio::AudioSystem> Create(
      rex::runtime::FunctionDispatcher* function_dispatcher);

  X_STATUS CreateDriver(size_t index, rex::thread::Semaphore* semaphore,
                        rex::audio::AudioDriver** out_driver) override;
  void DestroyDriver(rex::audio::AudioDriver* driver) override;
};

// The shipping backend: SDL, but silent instead of dead when there is no device.
//
// The SDK's SDL system (src/audio/sdl/sdl_audio_system.cpp, CreateDriver) returns
// X_STATUS_UNSUCCESSFUL when SDL_OpenAudioDeviceStream cannot open the default
// playback device, and a game that treats that as fatal dies at start-up, after
// the window appears and before anything is drawn: to a player, a graphics crash.
// There is nothing rare about no device: a display that has slept has usually
// taken its HDMI sound with it, and a player who unplugged their headphones may
// have no default device either.
//
// So try SDL, and if it will not open, run the silent driver rather than failing
// the guest, and say so at ERROR in a line that names the cause and the fix.
class ResilientAudioSystem : public rex::audio::AudioSystem {
 public:
  explicit ResilientAudioSystem(rex::runtime::FunctionDispatcher* function_dispatcher);
  ~ResilientAudioSystem() override;

  static bool IsAvailable() { return true; }
  static std::unique_ptr<rex::audio::AudioSystem> Create(
      rex::runtime::FunctionDispatcher* function_dispatcher);

  X_STATUS CreateDriver(size_t index, rex::thread::Semaphore* semaphore,
                        rex::audio::AudioDriver** out_driver) override;
  void DestroyDriver(rex::audio::AudioDriver* driver) override;
};

}  // namespace rl_null_audio
