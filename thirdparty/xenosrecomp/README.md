# XenosRecomp's shader translator

The part of [XenosRecomp](https://github.com/hedge-dev/XenosRecomp) (MIT, see
`LICENSE.md`) that turns an Xbox 360 shader container into HLSL: commit
`990d03b` with `tools/xenosrecomp-rally.patch` applied. The game builds it in
(`src/rl_shader_build.cpp`) to translate the game's shaders on the player's
machine the first time they are needed; `scripts/build_shader_cache.py` does
the same from a checkout of the whole tool.

`pch.h` is new here: the includes and helpers the sources expect from the
tool's precompiled header, without the parts only its main program uses.

To change the translator: edit these files and regenerate the patch against a
clean checkout, so both stay the same.
