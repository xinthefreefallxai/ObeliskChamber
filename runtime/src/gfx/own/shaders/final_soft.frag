#version 450
#extension GL_GOOGLE_include_directive : require
// The soft glow over the whole picture, in a small one of always the same height, so that it is as wide with many lines as with few: first the exposed scene
// through a film curve and a contrast curve, so that only what is bright is left, then a blur of nine weights in five reads for each direction. The last pass
// adds the result to the scene, without the exposure.
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
layout(set = 0, binding = 0) uniform sampler2D u_from;
layout(std430, set = 0, binding = 2) readonly buffer Exposure { float exposure; } measured;
#include "soft_curve.glsl"
layout(push_constant) uniform Push {
    vec2 step;       // one texel along the blur's direction. First pass: the size of what a point of the small picture covers
    vec2 limit;      // the last texel's middle that holds a picture
    float contrast;
    float exposure;  // 0: the measured one
    float amount;    // above 0: the last pass
    int taps;        // above 0: the first pass, with so many reads across and down
} pc;
vec3 read(vec2 uv) { return textureLod(u_from, min(uv, pc.limit), 0.0).rgb; }
void main() {
    float exposure = pc.exposure > 0.0 ? pc.exposure : measured.exposure;
    if (pc.amount > 0.0) {
        o_color = vec4(exposure > 0.0 ? min(read(v_uv) * (pc.amount / exposure), 64000.0) : vec3(0.0), 0.0);
        return;
    }
    if (pc.taps == 0) {
        vec2 a = pc.step * 1.4092006, b = pc.step * 3.2979272;
        o_color = vec4(read(v_uv) * 0.2023601 + (read(v_uv - a) + read(v_uv + a)) * 0.3030532 + (read(v_uv - b) + read(v_uv + b)) * 0.0957667, 1.0);
        return;
    }
    vec3 sum = vec3(0.0);
    for (int y = 0; y < pc.taps; ++y)
        for (int x = 0; x < pc.taps; ++x) {
            vec3 c = read(v_uv + ((vec2(x, y) + 0.5) / float(pc.taps) - 0.5) * pc.step);
            sum += clamp(mix(c, vec3(0.0), isnan(c)), -64000.0, 64000.0);   // one bad pixel would spread
        }
    vec3 c = clamp(sum / float(pc.taps * pc.taps) * exposure, 0.0, 64000.0);
    o_color = vec4(soft_curve(c, pc.contrast), 1.0);
}
