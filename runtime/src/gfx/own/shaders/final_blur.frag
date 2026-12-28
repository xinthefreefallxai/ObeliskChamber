#version 450
#extension GL_GOOGLE_include_directive : require
// Pair adjacent taps by linear sampling (Daniel Rákos, Efficient Gaussian blur with linear sampling).
// Row 12 of Pascal's triangle, keeping the central nine, sums to 4070. Each side pairs 792 with 495,
// then 220 with 66. Their centres are 1 + 495/1287 and 3 + 66/286. The middle gets 924/4070.
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
layout(set = 0, binding = 0) uniform sampler2D u_from;
layout(push_constant) uniform Push {
    vec2 step;       // one texel along the direction
    vec2 limit;      // the last texel's middle that holds a picture
} pc;
#include "final_border.glsl"
vec3 read(vec2 uv) { return textureLod(u_from, min(uv, pc.limit), 0.0).rgb * inside(uv, vec2(textureSize(u_from, 0))); }
void main() {
    vec2 a = pc.step * 1.3846154, b = pc.step * 3.2307692;
    vec3 c = read(v_uv) * 0.2270270 + (read(v_uv - a) + read(v_uv + a)) * 0.3162162 + (read(v_uv - b) + read(v_uv + b)) * 0.0702703;
    o_color = vec4(c, 1.0);
}
