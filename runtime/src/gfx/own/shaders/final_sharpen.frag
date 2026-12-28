#version 450
// The last step after an upscaler: each point moves away from the mean of its four neighbours. That is done on light, after the tone curve, so
// the picture is decoded and encoded again here. Five points are decoded for each that is written: for sRGB the picture holds square roots, which cost
// next to nothing to undo.
layout(location = 0) out vec4 o_color;
layout(set = 0, binding = 0) uniform sampler2D u_picture;   // final.frag's
layout(push_constant) uniform Push {
    ivec2 last;       // the last pixel of the part that is sharpened
    float strength;   // 0: only copied
    uint encoding;    // of what is written: 0 sRGB, 1 linear, 2 PQ. What is read has the same, but square roots for 0
} pc;

vec3 decode(vec3 c) {
    if (pc.encoding == 0u) return c * c;
    if (pc.encoding == 1u) return c;
    vec3 p = pow(c, vec3(1.0 / 78.84375));                  // SMPTE ST 2084, 1.0 is 10000 nits
    return pow(max(p - 0.8359375, 0.0) / (18.8515625 - 18.6875 * p), vec3(1.0 / 0.1593017578125));
}
vec3 encode(vec3 c) {
    if (pc.encoding == 1u) return c;
    c = clamp(c, 0.0, 1.0);
    if (pc.encoding == 0u) return mix(c * 12.92, 1.055 * pow(max(c, 1e-6), vec3(1.0 / 2.4)) - 0.055, step(0.0031308, c));
    vec3 y = pow(c, vec3(0.1593017578125));
    return pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), vec3(78.84375));
}
vec3 at(ivec2 p) { return decode(texelFetch(u_picture, clamp(p, ivec2(0), pc.last), 0).rgb); }
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    if (pc.strength == 0.0) {
        o_color = vec4(texelFetch(u_picture, p, 0).rgb, 1.0);
        return;
    }
    vec3 c = at(p), around = at(p - ivec2(1, 0)) + at(p + ivec2(1, 0)) + at(p - ivec2(0, 1)) + at(p + ivec2(0, 1));
    o_color = vec4(encode(max(c + (c - 0.25 * around) * pc.strength / 3.0, 0.0)), 1.0);
}
