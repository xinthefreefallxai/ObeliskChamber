#version 450
#extension GL_GOOGLE_include_directive : require
// One direction of the soft picture behind a menu: a bell curve, two of its points with each read.
#include "clean.glsl"
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
layout(set = 0, binding = 0) uniform sampler2D u_picture;   // linear
layout(push_constant) uniform Push {                        // SoftenPush in own_blurs.cpp
    vec2 step, limit;                                       // one pixel along or across; the last place that holds a picture
    float fall;                                             // 1 / (2 * the bell's variance in pixels)
    uint pairs;                                             // on each side
} pc;
vec3 at(vec2 uv) { return clean(textureLod(u_picture, clamp(uv, vec2(0.0), pc.limit), 0.0).rgb); }
void main() {
    vec3 sum = at(v_uv);
    float weights = 1.0;
    for (uint i = 0u; i < pc.pairs; ++i) {
        float x = float(2u * i + 1u), near = exp(-x * x * pc.fall), far = exp(-(x + 1.0) * (x + 1.0) * pc.fall), both = near + far;
        if (both < 1e-6) break;
        vec2 way = pc.step * (x + far / both);
        sum += both * (at(v_uv - way) + at(v_uv + way));
        weights += 2.0 * both;
    }
    o_color = vec4(sum / weights, 1.0);
}
