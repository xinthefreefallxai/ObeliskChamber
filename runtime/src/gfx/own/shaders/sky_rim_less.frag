#version 450
#extension GL_GOOGLE_include_directive : require
// The sky over the edges of far things with fewer points, before it is softened (own_sky_rim.cpp).
layout(location = 0) out vec4 o_color;
layout(set = 1, binding = 0) uniform sampler2D u_from;
layout(push_constant) uniform Push {
    vec2 part;
    ivec2 reads;
} pc;
#include "covered.glsl"
void main() { o_color = covered(u_from, ivec2(gl_FragCoord.xy), pc.reads, pc.part, vec2(1.0)); }
