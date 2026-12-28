#version 450
#extension GL_GOOGLE_include_directive : require
// The soft glow over people alone, in four steps: the scene at half its size by the glow's curve, a blur of nine weights in five reads for each
// direction, and the result laid over people. The blur is made for people only, but what it reads across is not: a bright wall bleeds into a face.
#include "clean.glsl"
#include "soft_curve.glsl"
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
layout(set = 0, binding = 0) uniform sampler2D u_from;      // the scene, linear and not exposed yet, then the step before
layout(set = 0, binding = 1) uniform sampler2D u_people;    // alpha from 0.5: a person
layout(std430, set = 0, binding = 3) readonly buffer Exposure { float exposure; } measured;
layout(push_constant) uniform Push {                        // PeoplePush in own_blurs.cpp
    vec2 step;       // one texel along the blur's direction
    vec2 limit;      // the last texel's middle that holds a picture
    float contrast;
    float exposure;  // 0: the measured one
    float amount;
    uint kind;       // 0: by the curve, 1: the blur, 2: over people, added by the blending
} pc;
vec3 read(vec2 uv) { return textureLod(u_from, min(uv, pc.limit), 0.0).rgb; }
void main() {
    float exposure = max(pc.exposure > 0.0 ? pc.exposure : measured.exposure, 1e-12);
    if (pc.kind == 0u) {
        o_color = vec4(soft_curve(clamp(clean(read(v_uv)) * exposure, 0.0, 64000.0), pc.contrast), 1.0);
        return;
    }
    o_color = vec4(0.0);
    ivec2 size = textureSize(u_people, 0);
    if (texelFetch(u_people, min(ivec2(v_uv * vec2(size)), size - 1), 0).a < 0.5) return;
    if (pc.kind == 1u) {
        vec2 a = pc.step * 1.4092006, b = pc.step * 3.2979272;
        o_color.rgb = read(v_uv) * 0.2023601 + (read(v_uv - a) + read(v_uv + a)) * 0.3030532 + (read(v_uv - b) + read(v_uv + b)) * 0.0957667;
    } else {
        o_color.rgb = min(read(v_uv) * (pc.amount / exposure), vec3(kBrightest));
    }
}
