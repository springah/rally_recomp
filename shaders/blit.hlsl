// The renderer's own copy shader: one triangle over the viewport, a rectangle
// of the source texture, each texel multiplied by a constant.
//
// Used for the picture's last step into the window (scaled, filtered) and for
// a resolve that scales what it copies (an exponent bias). A second pixel
// shader turns resolved depth into the bytes the console would have left in a
// 24_8 texture's memory, for a texture that views that memory as 8888.
// A third reads one sample of a multisampled source (antialiasing): depth cannot be
// averaged.
// Everything else the renderer draws with is the game's own shaders, translated.
//
// Compiled by scripts/gen_blit_blobs.py into src/rl_blit_blobs.h.

struct BlitParams {
    float4 uv_rect;   // the source rectangle: corner xy, size zw, in 0..1
    float4 scale;     // main_ps: multiplies the texel.
                      // main_ps_depth_bytes: x the stencil value (0..1), y the
                      // texture's component order (four 3-bit selectors)
};
[[vk::push_constant]] ConstantBuffer<BlitParams> g_params : register(b0, space2);

void main_vs(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0) {
    uv = float2((id << 1) & 2, id & 2);
    pos = float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
}

Texture2D<float4> g_source : register(t0, space0);
SamplerState g_sampler : register(s0, space1);

float4 main_ps(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    return g_source.SampleLevel(g_sampler, g_params.uv_rect.xy + uv * g_params.uv_rect.zw, 0.0f) * g_params.scale;
}

// One sample of a multisampled source, for depth and for the bytes of a depth and
// stencil word: the mean of two depths is a place where nothing is.
Texture2DMS<float4> g_source_ms : register(t0, space0);

float4 main_ps_one_sample(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    uint w, h, samples;
    g_source_ms.GetDimensions(w, h, samples);
    int2 at = int2((g_params.uv_rect.xy + uv * g_params.uv_rect.zw) * float2(w, h));
    return g_source_ms.Load(clamp(at, int2(0, 0), int2(w - 1, h - 1)), 0) * g_params.scale;
}

// The picture's last step into the window, through the console's display
// gamma ramp: 256 entries in one row, the red, green and blue the display shows
// for each value in the picture. The game sets the ramp; the console applies
// it as the picture leaves for the screen.
Texture2D<float4> g_ramp : register(t0, space2);

float4 main_ps_ramp(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float4 c = saturate(g_source.SampleLevel(g_sampler, g_params.uv_rect.xy + uv * g_params.uv_rect.zw, 0.0f) *
                        g_params.scale);
    float3 at = (c.rgb * 255.0f + 0.5f) / 256.0f;
    c.r = g_ramp.SampleLevel(g_sampler, float2(at.r, 0.5f), 0.0f).r;
    c.g = g_ramp.SampleLevel(g_sampler, float2(at.g, 0.5f), 0.0f).g;
    c.b = g_ramp.SampleLevel(g_sampler, float2(at.b, 0.5f), 0.0f).b;
    return c;
}

// A depth and stencil word is depth in its upper 24 bits and stencil in its
// lower 8. Read as 8888 its components are, from the low byte up: stencil, then
// depth's low, middle and high byte. The texture's component order then picks
// among them (0-3 a component, 4 zero, 5 one).
float4 main_ps_depth_bytes(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float d = g_source.SampleLevel(g_sampler, g_params.uv_rect.xy + uv * g_params.uv_rect.zw, 0.0f).r;
    uint depth = uint(saturate(d) * 16777215.0f + 0.5f);
    float4 c = float4(g_params.scale.x, float(depth & 0xFF) / 255.0f, float((depth >> 8) & 0xFF) / 255.0f,
                      float((depth >> 16) & 0xFF) / 255.0f);
    uint order = uint(g_params.scale.y + 0.5f);
    float4 o;
    for (uint lane = 0; lane < 4; ++lane) {
        uint sel = (order >> (3 * lane)) & 7;
        o[lane] = sel < 4 ? c[sel] : (sel == 4 ? 0.0f : (sel == 5 ? 1.0f : c[lane]));
    }
    return o;
}
