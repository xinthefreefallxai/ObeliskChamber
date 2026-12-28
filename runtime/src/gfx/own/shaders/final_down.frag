#version 450
#extension GL_GOOGLE_include_directive : require
// One step down of the bloom chain: half the size, the mean of 2x2 pixels. The first step keeps only what is brighter than the threshold.
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
layout(set = 0, binding = 0) uniform sampler2D u_from;
layout(std430, set = 0, binding = 2) readonly buffer Exposure { float exposure; } measured;
layout(push_constant) uniform Push {
    vec4 bright;     // threshold, start of the soft knee, its width, 1 / (4 * half the width). A threshold below 0: take everything
    vec2 limit;      // the last texel's middle that holds a picture (the split view fills only a part)
    float exposure;  // factor for the first step
    float automatic; // 1: times the measured exposure
    vec2 part;       // as covered() has them. 0: a step up, or the first step of a picture that is taken with all of its lines
    ivec2 reads;
} pc;
#include "final_border.glsl"
const float kMost = 64000.0;   // of what the images hold: a little less than either of their formats can
vec3 clean(vec3 c) { return clamp(mix(c, vec3(0.0), isnan(c)), 0.0, kMost); }   // one bad pixel would spread over the whole picture
vec3 bright(vec3 c, float exposure) {
    c = clean(clean(c) * exposure);
    float top = max(c.r, max(c.g, c.b));
    float soft = clamp(top - pc.bright.y, 0.0, pc.bright.z);
    return c * max(soft * soft * pc.bright.w, top - pc.bright.x) / max(top, 1e-5);
}
#include "covered.glsl"
void main() {
    if (pc.bright.x < 0.0 && pc.part.x > 0.0) {   // further down
        o_color = vec4(clean(covered(u_from, ivec2(gl_FragCoord.xy), pc.reads, pc.part, pc.limit).rgb), 1.0);
        return;
    }
    if (pc.bright.x < 0.0) {
        o_color = vec4(clean(textureLod(u_from, min(v_uv, pc.limit), 0.0).rgb) * inside(v_uv, vec2(textureSize(u_from, 0))), 1.0);
        return;
    }
    ivec2 p = ivec2(gl_FragCoord.xy) * 2, last = ivec2(pc.limit * vec2(textureSize(u_from, 0)));
    float exposure = pc.exposure * (pc.automatic != 0.0 ? measured.exposure : 1.0);
    vec3 sum = vec3(0.0);
    for (int i = 0; i < 4; ++i) {
        ivec2 at = p + ivec2(i & 1, i >> 1);
        sum += bright(pc.part.x > 0.0 ? covered(u_from, at, pc.reads, pc.part, pc.limit).rgb : texelFetch(u_from, min(at, last), 0).rgb, exposure);
    }
    o_color = vec4(sum * 0.25, 1.0);
}
