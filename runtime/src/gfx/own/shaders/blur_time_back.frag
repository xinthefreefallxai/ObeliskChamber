#version 450
#extension GL_GOOGLE_include_directive : require
// Time runs backwards: a wave from the middle washes the world in two colours and turns people into negatives, a second one leaves the world in
// one tint and gives people and marks (health bars, the cursor) their own colours back. In light as it is shown: 1 is the display's white.
#include "clean.glsl"
layout(location = 0) out vec4 o_color;
layout(set = 0, binding = 0) uniform sampler2D u_picture;   // linear, not exposed yet
layout(set = 0, binding = 1) uniform sampler2D u_people;    // alpha from 0.5: a person. (0, 0, 0, 64/255) as a whole: a mark. The 64 alone is on surfaces too
layout(std430, set = 0, binding = 3) readonly buffer Exposure { float exposure; } measured;
layout(push_constant) uniform Push {                        // BackPush in own_blurs.cpp
    vec4 dark, bright;   // the wash where the world is dark and where it is bright; w: its share, white
    vec4 tint;           // w: the exposure, 0: the measured one
    vec2 waves;          // how far the two have come, in heights of the picture
    vec2 size;
    uint people;         // 0: u_people holds nothing. 2: neither, and u_picture is laid over one that is washed already: its alpha is the part of that which stays
} pc;
const vec3 kLuma = vec3(0.299, 0.587, 0.114);               // the game's
const float kSoft = 0.15;                                   // the second wave's edge, in heights. The first one's is a whole height

// The late picture is what is added to the finished one, so what takes light away is below 0 there.
vec3 kept(vec3 c) { return pc.people == 2u ? clamp(mix(c, vec3(0.0), isnan(c)), -kBrightest, kBrightest) : clean(c); }

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    float to_shown = max(pc.tint.w > 0.0 ? pc.tint.w : measured.exposure, 1e-12) / pc.bright.w;
    vec4 from = texelFetch(u_picture, p, 0);
    vec3 c = kept(from.rgb) * to_shown;
    float behind = pc.people == 2u ? from.a : 0.0;          // has its share of the dark colour already
    vec4 who = pc.people == 1u ? texelFetch(u_people, p, 0) : vec4(0.0);
    bool person = who.a >= 0.5, mark = who.r + who.g + who.b == 0.0 && abs(who.a * 255.0 - 64.0) < 0.5;
    float r = length((gl_FragCoord.xy - 0.5 * pc.size) / pc.size.y);
    float first = 1.0 - smoothstep(pc.waves.x - 1.0, pc.waves.x, r), second = 1.0 - smoothstep(pc.waves.y - kSoft, pc.waves.y, r);
    vec3 washed = mix(c, mix(pc.dark.rgb, pc.bright.rgb, clamp(dot(clamp(c, 0.0, 1.0e4), kLuma), 0.0, 1.0)) - pc.dark.rgb * behind, pc.dark.w);
    vec3 before = person ? clamp(1.0 - c, 0.0, 1.0) : washed;
    // Towards the borders a little of the wash comes through.
    vec3 after = person || mark ? c : mix(dot(c, kLuma) * pc.tint.rgb, washed, 0.05 * smoothstep(0.3, 0.8, r));
    o_color = vec4(kept(mix(mix(c, before, first), after, second) / to_shown), from.a);   // white itself can be too bright for a very low exposure
}
