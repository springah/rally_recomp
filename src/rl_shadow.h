// SEGA Rally Online Arcade -- the D3D9 state shadow (native renderer, step 1).
//
// Keeps, from the same pass-through hooks as the call tracer, the state a draw
// runs under: shaders, vertex declaration, streams, indices, textures, render
// targets, viewport, scissor, the render and sampler states set through
// functions, and the shader-constant uploads since the last draw. Today its only
// consumer is the frame dump (RL_DUMP_FRAME); the native renderer will read the
// same record.
#pragma once

#include <cstddef>
#include <cstdint>

#include <rex/ppc/context.h>

namespace rl_shadow {

// True when RL_DUMP_FRAME is set (the only consumer so far).
bool Enabled();

// Before and after the guest function of trace-table entry `index` runs.
void Pre(size_t index, const PPCContext& ctx, const uint8_t* base);
void Post(size_t index, const PPCContext& ctx, const uint8_t* base);

}  // namespace rl_shadow

namespace rl_d3d9_trace {

// From the tracer, for the shadow: the trace-table index of a D3D9 name (-1 if
// it is not in the table), an entry's name, the number of entries, and the hash
// of the shader container a shader object was created from (0 if unknown).
int IndexOfName(const char* name);
const char* NameOf(size_t index);
size_t EntryCount();
uint64_t ShaderHashOfObject(uint32_t shader_object);

}  // namespace rl_d3d9_trace
