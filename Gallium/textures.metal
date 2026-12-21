// Texture and sampler cases for the AIR translator. textures.c draws each
// fragment function over a 16x16 target and checks every pixel.
#include <metal_stdlib>
using namespace metal;

struct Varyings {
    float4 position [[position]];
    float2 uv;
    float4 tint;
};

// The tint comes from a texture and a bound sampler in the vertex stage.
vertex Varyings drawQuad(uint vid [[vertex_id]], constant float4 *positions [[buffer(0)]],
                         constant float2 *coordinates [[buffer(1)]], texture2d<float> image [[texture(0)]],
                         sampler bound [[sampler(0)]]) {
    Varyings out;
    out.position = positions[vid];
    out.uv = coordinates[vid];
    out.tint = image.sample(bound, float2(0.125f), level(0));
    return out;
}

fragment float4 sampleBound(Varyings in [[stage_in]], texture2d<float> image [[texture(0)]],
                            sampler bound [[sampler(0)]]) {
    return image.sample(bound, in.uv);
}

fragment float4 sampleRepeat(Varyings in [[stage_in]], texture2d<float> image [[texture(0)]]) {
    constexpr sampler repeat(address::repeat);
    return image.sample(repeat, in.uv * 2.0f);
}

fragment float4 sampleLevel(Varyings in [[stage_in]], texture2d<float> image [[texture(0)]]) {
    constexpr sampler mips(mip_filter::nearest);
    return image.sample(mips, in.uv, level(1));
}

fragment float4 sampleBias(Varyings in [[stage_in]], texture2d<float> image [[texture(0)]]) {
    constexpr sampler mips(mip_filter::nearest);
    return image.sample(mips, in.uv, bias(3.0f));
}

fragment float4 sampleGradient(Varyings in [[stage_in]], texture2d<float> image [[texture(0)]]) {
    constexpr sampler mips(mip_filter::nearest);
    return image.sample(mips, in.uv, gradient2d(float2(0.5f, 0.0f), float2(0.0f, 0.5f)));
}

fragment float4 sampleBorder(Varyings in [[stage_in]], texture2d<float> image [[texture(0)]]) {
    constexpr sampler border(address::clamp_to_border, border_color::opaque_white);
    return image.sample(border, in.uv * 2.0f + -0.5f);
}

fragment float4 readTexel(Varyings in [[stage_in]], texture2d<half> image [[texture(0)]]) {
    return float4(image.read(uint2(in.uv * 4.0f)));
}

fragment float4 compareDepth(Varyings in [[stage_in]], depth2d<float> depth [[texture(1)]]) {
    constexpr sampler less(compare_func::less);
    float passed = depth.sample_compare(less, in.uv, 0.5f);
    return float4(passed, passed, passed, 1.0f);
}

fragment float4 sampleDepth(Varyings in [[stage_in]], depth2d<float> depth [[texture(1)]],
                            sampler bound [[sampler(0)]]) {
    float value = depth.sample(bound, in.uv);
    return float4(value, value, value, 1.0f);
}

fragment float4 measure(Varyings in [[stage_in]], texture2d<float> image [[texture(0)]]) {
    return float4(float(image.get_width()) * 0.0625f, float(image.get_height(1)) * 0.0625f,
                  float(image.get_num_mip_levels()) * 0.25f, 1.0f);
}

fragment float4 tint(Varyings in [[stage_in]]) {
    return in.tint;
}

fragment float4 gatherRed(Varyings in [[stage_in]], texture2d<float> image [[texture(0)]],
                          sampler bound [[sampler(0)]]) {
    return image.gather(bound, in.uv);
}
