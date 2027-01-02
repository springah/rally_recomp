# Building SEGA Rally Online Arcade from source

The layout and the steps are daytona_recomp's; that repository's BUILDING.md
explains each of them at more length.

## Prerequisites

| Tool | Version | Notes |
|------|---------|-------|
| CMake | 3.25+ | |
| Ninja | any | `winget install Ninja-build.Ninja` |
| LLVM / clang | 20+ (validated on 22) | The build uses the **clang++** (GNU) driver targeting the MSVC ABI |
| Git + Bash | any | `scripts/regen.sh` is a bash script; on Windows CMake applies the SDK's patch to SDL with git |
| Python 3 | any | `scripts/extract_game.py` |

**Windows:** the clang++ build targets `x86_64-pc-windows-msvc`, so it needs the
MSVC headers and libraries and the Windows SDK (a "x64 Native Tools" prompt sets
them; `build.ps1` enters that environment by itself).

## Game files

Provide your own SEGA Rally Online Arcade XBLA package (a LIVE/STFS file with no
extension, under `Content\0000000000000000\58410AC2\000D0000\` on the console's
storage) and extract it from the repository root:

```sh
python3 scripts/extract_game.py <package>
```

This unpacks the package into `extracted/` (the game data root for a
build-folder run, passed as `--game_data_root=extracted`) and copies the
executable to `assets/default.xex` (the codegen input). `game/`, `extracted/`
and `assets/` are gitignored. The script does not compare `default.xex` with the
one this port is made for: CMake does before a build, and the game at every start.

The package this tree was prepared against: title `58410AC2`, media ID
`210F5728`, version 0.0.0.2, 1,314,652,160 bytes, sha256
`a88feb99d93d605712a8df2fb055ff486c229bc2e06903bcee82b65bef428a19`;
`default.xex` sha1 `548128725a5f1e89c32565a1a95ce81bd1b0bce4`.

## Build

### The short road (Windows): `build.ps1`

```powershell
git clone -c core.symlinks=true --recurse-submodules <repo-url> rally_recomp
cd rally_recomp
.\build.ps1 -GameSource "D:\path\to\your\content\package" -Run
```

`build.ps1` fetches missing submodules and repairs libmspack's symlinks,
installs any missing tool through winget, enters the x64 developer environment,
builds the ReXGlue CLI, extracts your package (skipped when `extracted/` and
`assets/default.xex` already exist, so a bare `.\build.ps1` is a rebuild), runs
`scripts/regen.sh`, and builds the `win-amd64-release` preset. The compiler
output goes to `out/build/*.log`.

### By hand

```sh
# 1. the ReXGlue CLI
cmake --preset win-amd64 -S thirdparty/rexglue-sdk -B thirdparty/rexglue-sdk/out/build/win-amd64
cmake --build thirdparty/rexglue-sdk/out/build/win-amd64 --config Release --target rexglue

# 2. the recompiled code (generated/, gitignored)
scripts/regen.sh

# 3. the game
cmake --preset win-amd64-release
cmake --build out/build/win-amd64-release --target rally
```

The [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk) is a submodule at
`thirdparty/rexglue-sdk`, pinned at a recorded commit of the
[springah/rexglue-sdk](https://github.com/springah/rexglue-sdk) fork (branch
`unified/main`). This game needs two changes of it: the `physical_alloc_slack`
setting (`02c6106`), and repeating timers that hold their period on Windows,
without which a race runs at about half speed (`a42ceee`). An SDK without the
second builds and runs, too slowly. The commit this repository pins, `c188d9d`, has
both, and the wheel force calls this game uses, without which the port does not
build. Set `REXSDK_DIR` at configure time to build against another checkout.

The in-game settings menu is the
[ports_menu](https://github.com/springah/ports_menu) library, shared with the
sibling ports: a submodule at `thirdparty/ports_menu`. To build against another
checkout, add `-DRALLY_PORTS_MENU_DIR=<path>` to the first line of step 3. It
uses the Dear ImGui the SDK builds. Its second part, `ports_menu_rexglue` (folder
`rexglue/`), has what any game on this SDK needs around the menu; `src/rl_menu*`
has this game's settings, pages and words. The set-up window's pages are the
library's too: `CMakeLists.txt` switches them on (`PMENU_REXGLUE_SETUP`), and they
need an SDK with `rex/ui/ui_ticker.h` (`16b623e`). The updater, the file chooser, the
archive reader and SHA-1 are its third part, `ports_menu_files` (folder `files/`,
switched on with `PMENU_BUILD_FILES`); `src/rl_updates.cpp` tells the updater which
repository and files are this game's.

A clone made without `--recurse-submodules` gets all of them with
`git submodule update --init --recursive`.

Function-entry seeds the analyzer cannot find on its own live in
`rally_functions.toml`.

After a change to the hand-written sources, `scripts\incbuild.ps1` rebuilds only
what changed (no code generation; `build.ps1` regenerates everything and the
whole game compiles again).

To make a zip for players from the release build, see
[RELEASING.md](RELEASING.md): `scripts\stage_release.ps1 <version> -DxcDir
<DirectXShaderCompiler release folder>`, with the hand checks before
publishing. The version is `project(rally VERSION ...)` in `CMakeLists.txt`.

## Tools for looking into a run

- `rally.map` is written beside `rally.exe`. `python scripts/resolve_map.py
  <rally.map> <offset>` turns a crash's fault offset into a function name
  (`sub_XXXXXXXX` is the guest function at that address).
- `REX_HARVEST_INVALID=1` in the environment makes the SDK log calls to guest
  addresses that are not registered functions and carry on, instead of stopping
  at the first. Each one logged needs a seed in `rally_functions.toml`.
- `RL_TRACE_D3D9=1` logs, every 600 frames, how often each of the game's D3D9
  entry points was called and how many shaders were created and drawn with
  (`src/rl_d3d9_trace.cpp`), with a census of primitive types, texture formats,
  render targets and resolves. `RL_DUMP_SHADERS=1` also writes the shader
  containers the game creates to `rl_shaders/` in the working directory.
- `RL_DUMP_FRAME=3000` (or `400,3000`, or `1200:600:4` for start:step:count)
  writes `rl_frames/frame_<n>.txt` for those frames: every draw with the state
  it ran under, the clears, resolves and target changes in between, and a table
  of the frame's passes (`src/rl_shadow.cpp`).
- `RL_PROFILE=95,20` samples the frame thread for 20 seconds, starting 95
  seconds after the first picture, and writes `logs/profile_<pid>.txt`
  (`src/rl_profile.cpp`, Windows). `python scripts/profile_report.py
  <profile> <rally.map> [rows] [part of a name]` prints where the thread was by
  function, by source file or DLL and by caller; with the last argument, who
  calls the functions with that in their name. The map file must be the one
  written with the exe that made the profile.
- `RL_AUTOPILOT_SCRIPT="26:Start 34:A 42:A 50:A 58:A 72:Drive"` presses pad
  buttons at the given seconds where the game reads its controller, so a test
  run needs no input to the window (`src/rl_autopilot.cpp`). That script goes
  from the title screen into a Championship race and holds the throttle.
- `scripts/capture_window.ps1 -ProcessId <pid> -OutFile <png>` saves a picture
  of the game's window, also when it is behind other windows.

## The native renderer

The game is drawn by the native renderer, `src/rl_plume.cpp`: the boot screens,
the title, the menus and a race. An ordinary build, and a release, has no other.
See `docs/NOTES_native_renderer_plan.md`, and "The emulated renderer" below for the
other one a developer can build in.

It needs the game's shaders translated, on the machine that has the game. The
game does that itself: XenosRecomp's translator is built in
(`thirdparty/xenosrecomp`, `src/rl_shader_build.cpp`), and with the DirectX
shader compiler beside the executable (`dxcompiler.dll` of DirectXShaderCompiler
v1.8.2505.1; a release before 1.8.2505 needs its `dxil.dll` too, for Direct3D 12;
`RELEASING.md` says why) a shader that `rally_shaders.bin` does not have is translated and compiled the first time the
game creates it, on threads of its own, and the file is written to the cache
folder (`[Storage] cache_path` in `rally.ini`, `cache` beside the executable by
default) when they are done. A file beside the executable, where earlier builds
kept it, is still read when the cache folder has none; what is built after that
goes to the cache folder. If the file cannot be written, the log says so once
and the game goes on with the shaders in memory. The game creates all 1,056 of
its shaders as it starts: a first run builds them in about five seconds on a
twelve-thread processor, while the boot screens show with "Preparing shaders:
n of m" at the bottom left. Only the form the renderer in use needs is built
(DXIL for D3D12, SPIR-V for Vulkan); the other is added by the first run that
needs it. Without the compiler the game draws only what the file already has, and
when the file has nothing usable either, a message box says which file is missing
and the game ends. Windows only so far. `RL_TEST_DXC_VERSION=1.8.2505.0` takes
`dxcompiler.dll` for one of that release, whatever it is.

The same file can be made ahead of time, which is how the translator is
worked on:

1. Build XenosRecomp (https://github.com/hedge-dev/XenosRecomp, commit
   `990d03b`) with `tools/xenosrecomp-rally.patch` applied (`git apply`).
   `thirdparty/xenosrecomp` is the same translator: keep the two the same.
2. Run the game once with `RL_DUMP_SHADERS=1` set, up to the title screen. It
   writes `rl_shaders/` beside the executable.
3. Make the shader file beside the executable:

```sh
python scripts/build_shader_cache.py out/build/win-amd64-release/rl_shaders <XenosRecomp folder> \
    out/build/win-amd64-release/rally_shaders.bin <a scratch folder>
```

A file built by the game and one built by the script hold the same entries
(checked again for version 2 of the file, 2026-12-23: flags, switches, vertex
inputs and DXIL sizes of all 1,056).

`rally_shaders.bin` is made from the game's data: do not commit or share it.

`RL_PLUME_BACKEND=vulkan` runs the native renderer on Vulkan instead of D3D12
on Windows (a test switch; the pictures look the same). When D3D12 offers no
device the renderer tries Vulkan by itself; when neither works a message box
says so and the game ends.

Under the native renderer F4 (or Start+Back, or both sticks pressed in) opens
the settings menu, which `src/rl_menu*.cpp` fills, and `rally.ini` beside the
executable (written at the first run) holds the settings, with the same
sections and keys as daytona_recomp's `daytona.ini`. The game goes on behind the
menu and gets no input while it is open. Under the emulated renderer F4 opens the
SDK's own settings dialog.

Switches for looking into the native renderer (environment variables):

- `RL_PLUME_DUMP_PASSES=<frame>` writes what every resolve of that frame left
  in its destination to `rl_frames/pass_*.ppm`: where in a frame a picture
  goes wrong.
- `RL_PLUME_DUMP_TEXTURE=<width>x<height>` writes the first few textures of
  that size as the renderer reads them.
- `RL_PLUME_HASH_FRAMES=<frame>:<count>` logs a checksum of each of those frames'
  finished picture: for comparing two builds.
- `RL_PLUME_TRACE_PS=<pixel shader hash>` logs what the first draws with that
  shader sample and their first constants. `RL_PLUME_TRACE_VS=<vertex shader
  hash>` logs, once every 300 frames, some of the vertex constants of each
  draw with that shader and how many were written directly.
  `RL_PLUME_LOG_LAYOUTS=1` logs each vertex layout the renderer builds.
- `RL_PACING_LOG=1` logs the game's own frame pacing values at Swap and the
  sleeps and timers it asks for (works with the emulated renderer too), how near
  the sound came to running dry, and what the overlay's hook (the settings menu)
  took of the game's frame.
- `RL_PLUME_SYNC=1` waits for the GPU at every frame, `RL_PLUME_NO_KEPT_BUFFERS=1`
  converts vertices at every draw, `RL_PLUME_SKIP_INDEXED=1` skips the indexed
  draws: for comparing frame times. `RL_PLUME_NO_CULL=1` draws both faces of
  everything.
- `RL_PLUME_LOG_CONVERTED=1` lists, in each report, the buffers whose vertices
  were converted at the draw instead of kept, and why.
- `RL_PLUME_SCALE=2` draws at that internal resolution whatever `[Graphics]
  internal_resolution_scale` says (0 = the window's own size), and
  `RL_TEST_SCALE=<swap>:<scale>` picks that scale at that swap, as the settings
  row would. `RL_TEST_MAX_TEXTURE=4096` acts as a graphics card that makes no
  larger picture: the resolution steps down to one it can make.
- `RL_PLUME_AA_SCRIPT=<swap>:4[,<swap>:off...]` picks `[Graphics] antialiasing` at those
  swaps, as the settings row would. `RL_TEST_AA_REFUSE=8` acts as if there were no
  memory for 8 samples or more, `=-8` as if the card did not have them, and
  `RL_TEST_AA_PIPELINE=8:3` as if no pipeline with 8 could be made after the third: the
  log has to say so and the picture goes on with the next lower count.
- `RL_ASPECT=21:9` draws the picture at that shape whatever `[Graphics]
  aspect_ratio` says (`W:H`, a number, or `auto` for the window's shape; 4:3 to
  32:9), and `RL_TEST_ASPECT=<swap>:<shape>[,<swap>:<shape>...]` picks those
  shapes at those swaps, as the settings row would (for a change mid-run).
  At any shape but 16:9 the game's 2D (HUD, menus, text, loading box, result
  tables) is drawn in the centre 16:9 block and what covers the whole screen
  still does (`Hud2DKindOf` in `src/rl_plume.cpp`); `RL_ASPECT_HUD=0` turns
  that off (the 2D stretched with the picture, as before it).
  `[Display] resolution` in `rally.ini` sets the window's size, also over
  `--window_width` / `--window_height` on the command line.
- `RL_HUD_POSITION=edges` (or `centre`) places the race HUD so whatever `[Graphics]
  hud_position` says, and `RL_TEST_HUD_POSITION=<swap>:edges[,<swap>:centre...]`
  picks it at those swaps, as the settings row would. For finding out what makes a
  piece of the HUD (`src/rl_hud.cpp`): `RL_HUD_LOG=1` names, once each, the places
  in the game that add a quad to a 2D list, and
  `RL_PLUME_TRACE_2D=<swap>[,<swap>...]` lists the 2D draws of those frames.
- `RL_PLUME_NO_GAMMA=1` leaves the game's display gamma ramp out of the last
  copy into the window whatever `[Graphics] gamma_ramp` says, and
  `RL_GAMMA_LOG=1` prints some of the ramp's entries.
  `RL_PLUME_ANISO=<n>` overrides `[Graphics] anisotropic_filtering` (-1 the
  game's, 0 none, 2 to 16), `RL_PLUME_LOG_SAMPLERS=1` lists each sampler's
  settings as it is first made, and `RL_PLUME_TEST_BIAS=<levels>` adds to every
  sampler's level-of-detail bias.
- `RL_PLUME_NO_BRIGHTNESS_COUNT=1` answers the game's brightness measurement with 1000
  pixels for every range, as before the renderer counted them (`src/rl_brightness.cpp`):
  every course then keeps its dark set of colour numbers. `RL_PLUME_LOG_BRIGHTNESS=1`
  logs the counts, the mean the game makes of them, the set it picks and what the
  counting costs.
- `RL_PLUME_ASYNC_CONVERT=0` converts every draw's vertices at the draw instead
  of on helper threads, and `RL_PLUME_CHECK_ASYNC=1` converts both ways and
  logs how many batches differ (slow: it reads the converted vertices back).
- `RL_PLUME_REREAD=256x256` reads textures of that size from guest memory again
  every frame, whatever the change probe says, and `RL_PLUME_HALF_SHADOW=1`
  gives the 16_16 shadow target its old half-float form: for comparing.
- `RL_PLUME_NO_MIPS=1` reads only the first level of every texture.
  `RL_PLUME_VSYNC=0` or `1` overrides `[Display] vsync`.
  `RL_TEST_NO_IMMEDIATE=1` (Vulkan only) pretends a desktop without the present
  mode that tears, `=2` one without mailbox as well: with V-Sync off the log and
  the Display page have to say what is used instead.
  `RL_TEST_OTHER_SCREEN=<seconds>` with it moves the window, so to speak, to a
  screen that has them all: the choice has to be made again, and the line has to go.
  `RL_TEST_NO_MAILBOX=1` does the same for V-Sync on: no mailbox on the first screen,
  with `=2` none on the other one. The log and the Display page have to say "May tear
  on this screen", and "Waits for the screen" with `RL_TEST_NO_IMMEDIATE=1` as well.
  `RL_TEST_NO_SURFACE=<n>:<word>` refuses the window's next `n` surfaces (on D3D12
  the swap chains), from the first swap chain on whose reason in the log has the
  word in it (`first frame`, `set-up window`, `resize failed`; on Vulkan also
  `V-Sync changed` and `another screen`): one log line for each, and then the picture
  is back. `RL_TEST_NO_RESIZE=<n>` lets the next `n` resizes fail: the swap chain has
  to be made anew. These two put a function of their own in front of the system's, so
  they are only in a build made for the checks:
  `cmake --preset win-amd64-release -DRECOMP_TEST_HOOKS=ON`, then build. CMake
  remembers it: go back with `=OFF` and build again. An ordinary build, and a release,
  has them not and ignores the variables. (All other switches here only read a
  variable and are in every build.)
- `RL_FORCE_INTERVAL=<n>` puts that presentation interval in force whatever
  `[Display] refresh_rate` says (1 = every vblank, 2 = every second one).
  `RL_TICK_CAP=1` gives the race's step counter the game's own limit back, and
  `RL_SPRITES_EVERY_PICTURE=1` steps the per-call sprite list at every picture
  (see the notes on the frame rate).
- `RL_PLUME_WHOLE_CONSTANTS=1` sends every draw all 256 constant registers of
  each stage instead of the ones its shaders read, `RL_PLUME_SET_ALL=1` makes
  every draw set all of its state again, and `RL_PLUME_TIME_ALL=1` times every
  frame for the "ms a frame" report instead of one in eight: for comparing.
- `RL_MENU_SCRIPT="40:F4 42:Down 43:Pad.A 44:Pad.L3+R3 45:Pad.Start+Back:3500
  50:Click.640x360"` drives the settings menu: at those seconds and for 150 ms or
  the given number of milliseconds a key (the names the `keybind_*` settings
  use), pad buttons (`Up Down Left Right Start Back L3 R3 LB RB A B X Y`, joined
  with `+`), or the left mouse button at a point of the window. Only the menu gets
  them, never the game, and nothing is sent to any window; a row that would open a
  browser or a folder, or start the program again, only says so in the log of such
  a run. The log says what each press did and where the cursor went (`menu:` and
  `menu script:` lines). `REX_PAD_SCRIPT` and `MNK_KEY_SCRIPT` (the SDK's) press
  what the menu and the game both read.
- `RL_INPUT_LOG=1` logs every change in what the game is handed of a pad (the
  keyboard's keys are a pad to it).
- `RL_VIDEO_MODE_LOG=1` logs what the game is told is the console's video mode,
  at its start, at every new window size and whenever it changes, and whether the
  game went into its own 4:3 mode (it asks at its start only). It is 1280x720
  whatever the window is, unless a video mode is given by hand
  (`--video_mode_width`, `--video_mode_height`, or the two as flat lines of
  `rally.ini`).
- `RL_KEY_TEST="40:F7 50:F11:2000"` taps a key the way the window delivers it (or
  holds it for those milliseconds, with the keyboard's repeats): the settings
  menu gets it first, then the key binds (achievements, fullscreen).
- `RL_CLICK_TEST=30:640,700` clicks once at that place of the SDK's settings
  screen, 30 seconds in (only with `--gpu_plugin=xenos`; nothing is sent to any
  window). Look at a picture first: it presses whatever is there.
- `RL_TEST_FULLSCREEN=<swap>:<1|0>[,<swap>:<1|0>...]` goes into fullscreen (1) or
  back to a window (0) at those swaps, as F11 would; the choice is written to
  `[Display] fullscreen` at once.
- `RL_TEST_ACHIEVEMENTS=<seconds>` writes the game's achievements to the log that
  long after the first picture and shows the "Achievement unlocked" notice for
  the first one; it unlocks nothing (`src/rl_achievements.h`).
- `RL_TEST_UPDATE_CHECK=<seconds>` asks for the newest release that long after the
  first picture, as a button in the running game would, and logs the answer; with
  `RL_TEST_UPDATE_RESTART=1` a newer one is followed by the restart into the
  Updates page. `RECOMP_UPDATE_TEST_URL=http://127.0.0.1:<port>` stands in for
  GitHub in every check (`ports_menu_files/self_update.h`): set it for any test, and only
  with it does `RL_UPDATE_AUTO="install,restart"` press the buttons of the Updates
  page (`rally.exe --update`; also `cancel` and `quit`) and answer the question of a
  start (`yes`, `not now`, `skip`). The address has to be of
  exactly that form. Do this in a copy of the program folder only: it replaces files.
- The check that every start makes by itself (`rl_updates::AskAtStart`) is left out in a
  run nobody watches: with `RECOMP_NO_BOXES`, `RL_QUIT_AFTER`, `RL_NOAUDIO`,
  `RL_AUTOPILOT_SCRIPT`, `RL_MENU_SCRIPT`, `RL_KEY_TEST`, `REX_PAD_SCRIPT` or
  `MNK_KEY_SCRIPT` set, or a stand-in for GitHub. `RECOMP_UPDATE_TEST_START=1` makes it
  all the same, with a stand-in only. What came of it is one line in the log, `update
  check at start: ...`. A developer's own start asks GitHub too, unless `rally.ini` says
  `check_at_start = false`.
- `RL_QUIT_AFTER=<seconds>` quits by itself, in the set-up window as in the game.
- `RECOMP_NO_BOXES=1`, for EVERY run nobody watches: no message box of this port, the
  updater or the SDK. The text goes to the log or to stderr as `message box (not
  shown): ...`, and a question is answered with No (with `RECOMP_NO_BOXES=yes` and a
  valid stand-in for GitHub, Yes). `RECOMP_NO_BOXES=0` counts as not set.
  A stand-in for GitHub (`RECOMP_UPDATE_TEST_URL`) does the same. With it,
  `RL_UPDATE_BOXES=1` makes `--update` take the message-box route.
- `RL_TEST_INI_CUT=1` makes the first save of `rally.ini` fail half way.
- The update install (the library's `files/`, which has tests of its own) has a check
  with the real game as well, on Windows, in a scratch folder and against a stand-in
  for GitHub:

  ```sh
  python scripts/update_check.py --cur <rally.exe> --new <a build that calls itself 9.9.9> --game <folder with default.xex>
  ```

  The second one is a build with `-DRALLY_TEST_VERSION=9.9.9` (never release that).
  It needs a checkout of its own: a second build folder beside the ordinary one
  writes the SDK's libraries into the same `out` folder as the first. The check
  kills the program after each file operation of the exchange (not while its list is
  written, nor in the clean-up after a good update), damages files, starts a second
  copy, closes the window, and wants one whole version after every next start. It also
  tries the check at the start with its question, and the way back to the kept version
  by hand. Its switches, `RL_UPDATE_AUTO` and `RECOMP_UPDATE_TEST_SWAP`, do nothing without a
  valid `RECOMP_UPDATE_TEST_URL`. Not covered: a Windows shutdown, which does not
  wait for the exchange, a real power cut, GitHub itself. On the message-box route
  the install runs on the window's own thread: Windows may call the program
  unresponsive meanwhile.
- `RL_KEEP_LOGS=<n>` keeps the newest n files in `logs/` instead of 20 (0 keeps
  them all).
- `RL_TEST_PAUSE=<start>,<length>[;<start>,<length>...]` pauses the game for
  that many seconds from that many seconds after the process started: a trial
  of the pause the shared options menu will ask for (`src/rl_pause.h`). Paused,
  no task of the game runs, the last picture is presented again at the game's
  rate (the settings menu still opens and draws over it), the race makes no step
  and the game's sound is held. `RL_TEST_PAUSE_CLOCK=1` also holds the game's
  own clock, so menu timers (the title's wait before the attract demo) do not
  count the pause; `RL_TEST_PAUSE_SOUND=keep` leaves the sound running.
  Paused, the game reads no key, button or keystroke; after the pause, a key or
  button held then that the game did not see held before the pause reaches it
  only once it has been let go (`RL_TEST_PAUSE_RELEASE=off` turns that off, as
  a control). The SDK's `MNK_KEY_SCRIPT="38:Return 46:Space:3000"` holds
  keyboard keys through the key binds without touching the desktop, for these
  checks. Scripted keys need no focus, but otherwise obey what real ones do: while
  the port claims the keyboard (`InputSystem::SetKeyboardClaimedCallback`: the
  settings menu, for as long as it is open) or, under `--gpu_plugin=xenos`,
  while an overlay dialog has the keyboard, none of them reaches the game.
- `RL_TEST_NO_DEVICE=1` acts as if neither D3D12 nor Vulkan were there, and
  `RL_TEST_NO_COMPILER=1` as if the shader compiler were missing: for
  seeing the start-up messages on a PC that has everything.
- `RL_NOAUDIO=1` never opens a sound device (silent, for unattended runs), and
  with it `RL_AUDIO_DUMP=<file>` writes the game's front left and right sound
  to that file as raw 32-bit float stereo at 48 kHz. Without a sound device the
  game goes on in silence and the log says so (`src/rl_null_audio.cpp`).
- `RL_DUMP_FRAME` (above) works with either renderer.

`shaders/blit.hlsl` is the renderer's one shader of its own (the copy, the copy
through the gamma ramp, and depth as bytes); after editing it,
`python scripts/gen_blit_blobs.py <dxc.exe>` rewrites `src/rl_blit_blobs.h`.

## The emulated renderer (developers only)

The SDK's emulated GPU is the reference the native renderer is checked against. It
is only in a build made for that:
`cmake --preset win-amd64-release -DRALLY_EMULATED_GPU=ON`, then build. Such a build
still draws with the native renderer; `--gpu_plugin=xenos` on the command line draws
through the emulated GPU instead. That one takes `internal_resolution_scale` and
`anisotropic_filtering` from `rally.ini` too, and F4 opens the SDK's own settings
dialog, not the port's menu.

CMake remembers the option, also when `build.ps1` builds: go back with
`-DRALLY_EMULATED_GPU=OFF` and build again. In a build without it
`--gpu_plugin=xenos` changes nothing: the native renderer draws, and the log says so.
`scripts/stage_release.ps1` refuses a build that has it on.

## Run

```sh
out/build/win-amd64-release/rally.exe --game_data_root=extracted
```

A copy of the executable with the game data in an `assets` folder beside it runs
with no arguments.

### First start without the game in place: the set-up window

`rally.exe` started with no game to play (no `--game_data_root`, nothing in
`assets` beside it, and no `[Storage] game_path` in `rally.ini`) opens the
set-up window instead. Its pages come from `ports_menu`; what they do is
filled in by `src/main.cpp` (`OnFinalizePaths`), `src/launcher/` (the install)
and `src/rl_updates.cpp` (the Updates page). It takes the player's own copy in
any of these forms, recognised by what the files hold, not by their names:

- the package itself (the LIVE file with the long hexadecimal name), or a
  folder holding it, such as the `58410AC2\000D0000` folders copied off the
  console;
- a folder the package was unpacked to (one holding `default.xex`);
- a zip / 7z / rar file holding either (opened with Windows' own `tar.exe`);
- the same, dropped into a `gamedata` folder beside `rally.exe`.

Install unpacks the package (in C++, `src/rl_prepare.cpp`: the reader
`extract_game.py` uses) into `assets` beside the executable, checks that
`default.xex` is the one this port is made for and that the data files are
whole, and starts the game. The executable is known by the SHA-1 in
`src/rl_game_files.h`, and CMake stops when `assets/default.xex` is another
one. Game files it replaces are kept in a folder `game.before` beside `assets`.
"Play from where it is" copies nothing, checks the folder in the same way and writes
it into `rally.ini` `[Storage] game_path`. It also opens for `--rally_setup`, and
when the folder `game_path` names is gone.

Without the window:

```sh
rally.exe --prepare --game=<package> --data_root=<folder>
rally.exe --data_root=<folder>
```

The first unpacks into `<folder>/game` and checks it, printing
`progress <0-1> <text>` lines and `error: <reason>` (exit code 1) when it
cannot; the second plays from there, with `rally.ini`, `cache`, `logs` and the
saves (`saves`) in that folder too. Run again, `--prepare` sees the game is
already unpacked and stops, even without `--game`, unless one of the game's data
files is damaged or its `default.xex` is not the game's: then it unpacks the
package again. A `game` folder it replaces is always kept, as
`<folder>/game.before` (`game.before.2`, ... when that is taken).

This is how RecompLauncher sets the game up; [`recomplauncher.json`](recomplauncher.json),
which every release zip carries, tells it so. It also sets two variables. The
folder in `RECOMPLAUNCHER_DATA` counts as `--data_root` when that is not given
(the launcher's "Skip Easy Setup" passes no arguments; a game already in `assets`
is then still played from there). With `RECOMPLAUNCHER=1` this port's own
updates are off, because the launcher updates the game. The log says at every
start which folder is in use and why (`data folder: ...`). When the usual place
holds saves and the folder none, the log, the start-up line, the F4 Debug page
and the set-up window say so; nothing is moved or copied. A folder that cannot
be written to ends the start with a message and exit code 20
(`src/rl_data_folder.cpp`), which `recomplauncher.json` has words for. In every
line of the log the player's profile folder is written as `%USERPROFILE%`.

**A path of 260 bytes or more in UTF-8** (`src/rl_exe_path.cpp`) ends the start
with a message and exit code 21, before `wWinMain`: a graphics driver has taken
the whole PC down there. Never try it with a real folder of that length;
`RL_TEST_EXE_PATH_BYTES=<n>` makes the check believe the path has n bytes, if
that is more than it has: the variable cannot switch the check off.

**A PC without Direct3D 12** (`src/rl_delay_load.cpp`, Windows): `d3d12.dll` and
`dxgi.dll` are loaded at their first use, and when one is not there the game
names it in a message and ends with exit code 22. `RL_TEST_NO_DLL=d3d12.dll`
pretends it. `RL_TEST_MODULES_AT_GUARD=1` prints the DLLs that are loaded when
the path is checked.

**A damaged copy of the game** (`src/rl_game_files.cpp`): the game's data files
under `Resources` are compared with a table of sizes and checksums before each
start, and `default.xex` with its SHA-1 in `src/rl_game_files.h`. A data file that is
missing, empty, cut short or damaged is named in a message, and so is any other
`default.xex`; the start ends with exit code 23. "Play" in the set-up window looks
in the same way, but the window stays and says it on a page of its own.
`--prepare` unpacks such a copy again, and refuses a package that is damaged
inside, as the set-up window does with a package and with an unpacked folder.
`RL_ANY_GAME_FILES=1` starts it all the same, and is needed at every start. The data files are 1.3 GB, so a start reads
only those it has not found whole before: `cache/rally_game_files.txt` has their
sizes and dates (delete it to have them all read again). A start stops reading after
three seconds and the next one goes on (a slow drive, or a virus scanner that looks
at every file). A file that seems damaged is the exception: it is read to its end
before the start is refused, however long that takes.
`python scripts/gen_game_file_table.py <unpacked game> > src/rl_game_file_table.inc`
makes the table.

Test switches: `--rally_setup_source=<file or folder>` installs from it with
no clicks and plays (`--rally_setup_no_copy` plays it from where it is);
`RL_SETUP_STAY=1` stays on the result page after a scripted set-up that
worked; `RL_SETUP_FREE_BYTES=<n>` pretends the disk has that much room;
`RL_SETUP_INPUT_LOG=1` logs the window's mouse clicks.

The keyboard drives as in daytona_recomp: steer with Left / Right or A / D,
accelerate with Up or W, brake with Down or S; Space (or 2) is A, Backspace
(or 4) is B, Return or Escape is Start. The keys can be changed in
the settings menu (Controls, Keyboard keys).

`[Controller] stick_dead_zone` and `stick_speed` act on the stick as steering
(`src/rl_stick.cpp`, which says how the game treats it). daytona_recomp's third,
`stick_response`, is not here: it takes the bend out of that game's curve, and this
game's is a straight line already. `RL_STICK_LOG=1`, or "Stick log" on the Debug page,
writes what goes in and what comes out at every 20th step (`=2`: every one); `80:Stick=0.35` in `RL_AUTOPILOT_SCRIPT` holds
the stick at a place from that second on.

A steering wheel SDL finds becomes player 1's once it is used (`src/rl_wheel.cpp`;
`[Wheel] enabled = false` leaves it alone). It has been tried with stand-ins only,
never with a real one. With the emulated renderer the SDK's old settings screen does
not hold the game's force off while it is open. The test switches (with any of the
first three the real focus of the window does not count):

- `REX_FAKE_JOYSTICKS="Fake Wheel|346E:0004|wheel|3|14|0,32767,32767"` and
  `REX_FAKE_JOYSTICK_SCRIPT="75:0:a1=-32768/0.5 80:0:a0=16000/0.5 94:0:b4=1"` (the
  SDK's) plug in a stand-in wheel (name, ids, type, axes, buttons, where the axes
  rest) and move it: at 75 s axis 1 of device 0 to -32768 within half a second.
- `RL_WHEEL_PLUG="90:out 95:in"` unplugs it at those seconds and plugs another one
  in, which drives by itself after three seconds. With `RL_WHEEL_PLUG_TURN=1` it
  first turns from end to end for six seconds, as many wheels do when they are
  plugged in, and drives after twelve; while the window is not in front it says
  nothing, as with a real one.
- `RL_WHEEL_PROBE=1` tells the game that player 1 has a force feedback wheel with
  nothing behind it (the SDK's dry run: every force the game sends is in the log);
  the pad or the keyboard steers it. `=2` drives by itself in a race. With it
  `RL_WHEEL_PLUG` makes that wheel go and come.
- `RL_WHEEL_FOCUS="84:out 90:in"` acts as if the window had lost the focus and got it
  back: no force, and the game is given a wheel at rest.
- `RL_INPUT_LOG=1` also logs what the game is given of the wheel, and the car's
  gear. A stand-in counts as used once it was turned by a tenth, a pedal pressed to
  four fifths, or a button pressed, after it stood still for two seconds. `Drive` of
  `RL_AUTOPILOT_SCRIPT` is the pad beside it: it drives until the wheel moves.
