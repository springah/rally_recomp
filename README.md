# SEGA Rally Online Arcade ReXGlue Recompilation

**SEGA Rally Online Arcade** (Xbox 360 / XBLA, 2011) recompiled to run natively
on Windows, built on the [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk),
the same way as [daytona_recomp](https://github.com/springah/daytona_recomp).
No game files are included: you bring your own copy.

> **Status: early.** The game builds, starts, and plays: title screen, menus,
> saving, and a race on the Tropical stage have been driven by a scripted pad
> and draw correctly. The attract loop crashes while loading its second demo,
> about three minutes in (cause narrowed, not fixed). Not tried yet: a real
> controller, sound, the other stages and modes, split screen. It draws through
> the SDK's emulated GPU, which is here as a reference for a native renderer
> ([the plan](docs/NOTES_native_renderer_plan.md)) and is not meant to be the
> product. Nothing is released.

> **Built with heavy use of AI coding tools.** A hobby project: expect rough
> edges. No warranty.

## Build

On Windows, with your own package:

```powershell
.\build.ps1 -GameSource "D:\path\to\your\content\package" -Run
```

[BUILDING.md](BUILDING.md) has the prerequisites, the game files and the steps
by hand.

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
