# SEGA Rally Online Arcade ReXGlue Recompilation

**SEGA Rally Online Arcade** (Xbox 360 / XBLA, 2011) recompiled to run natively
on Windows, built on the [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk),
the same way as [daytona_recomp](https://github.com/springah/daytona_recomp).
No game files are included: you bring your own copy.

![A race on the Tropical stage in a 21:9 window](docs/race-21x9.jpg)

> **Status: early.** The game builds, starts, and plays: title screen, menus,
> saving, and races on the Tropical, Canyon, Alpine and Desert stages in
> Championship, Quick Race, Time Attack and Classic have been driven by a
> scripted pad and draw correctly, and the attract loop runs through its
> demos. Not tried yet: a real controller, sound by ear, the Lakeside stage.
> It draws through its own native renderer (D3D12, or Vulkan)
> ([the plan](docs/NOTES_native_renderer_plan.md)); the SDK's emulated GPU
> stays in, behind `--gpu_plugin=xenos`, as the reference to check it against.
> Nothing is released.

> **Built with heavy use of AI coding tools.** A hobby project: expect rough
> edges. No warranty.

## Build

On Windows, with your own package:

```powershell
.\build.ps1 -GameSource "D:\path\to\your\content\package" -Run
```

[BUILDING.md](BUILDING.md) has the prerequisites, the game files and the steps
by hand.

## First start

Started with no game in place, `rally.exe` opens a set-up window that asks
for your copy of the game: the package copied off your console (the file with
a long hexadecimal name), a folder it was unpacked to, or a zip / 7z / rar
holding either. It checks that it is this game and the version the program
was made for, unpacks it into the `assets` folder beside `rally.exe`, and
starts the game; later starts go straight in. No Python is needed for this.
Launchers can do the same without the window:
`rally.exe --prepare --game=<package> --data_root=<folder>`, then
`rally.exe --data_root=<folder>` ([BUILDING.md](BUILDING.md#first-start-without-the-game-in-place-the-set-up-window)).

## Credits

- [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk): Xbox 360 runtime and recompiler (Xenia-derived)
- [Xenia](https://github.com/xenia-project): the emulator ReXGlue's runtime is rooted in

## Legal

SEGA Rally Online Arcade, and all of its code, data, audio and artwork, are the
property of SEGA. This project is not affiliated with, endorsed by, or connected
to SEGA in any way.

- **No game data is distributed.** No content package, no game executable, no
  textures, no audio, no artwork. The port is inert without a package you
  provide.
- **The recompiled C++ is produced on your machine, from your own package.** It
  is a translation of SEGA's executable code, so it belongs to you no more than
  the game does. Don't redistribute it.

The port's own code is under the [BSD 3-Clause licence](LICENSE).

Third-party code in this repository keeps its own licence: the ReXGlue SDK
(`thirdparty/rexglue-sdk`), plume (`thirdparty/plume`, MIT), the shader
translator of XenosRecomp (`thirdparty/xenosrecomp`, MIT, Copyright 2025
hedge-dev and contributors), the DirectX Shader Compiler's interface headers
(`thirdparty/dxc/inc`, University of Illinois Open Source License, Copyright
Microsoft Corporation), smol-v
(`thirdparty/smol-v`, MIT or public domain), the Roboto Medium font embedded
for the settings screen (`src/rl_overlay_font.h`, Apache License 2.0,
Copyright 2011 Google Inc., https://github.com/googlefonts/roboto), and the
changes to XenosRecomp in
`tools/xenosrecomp-rally.patch` (XenosRecomp is MIT).
