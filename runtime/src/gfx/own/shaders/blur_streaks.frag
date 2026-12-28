#version 450
#extension GL_GOOGLE_include_directive : require
// The picture pulled towards a point: the mean of what lies on the way there, so its middle stays clean and the borders become streaks.
#include "clean.glsl"
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
layout(set = 0, binding = 0) uniform sampler2D u_picture;   // linear
layout(push_constant) uniform Push {                        // StreaksPush in own_blurs.cpp
    vec2 center, limit;                                     // the point and the last place that holds a picture, in shares, rows down
    vec2 size;                                              // of the picture in pixels
    float part;                                             // of the way to the point that a streak covers
    float spacing;                                          // pixels between two points
    uint least, most;                                       // points
} pc;
void main() {
    vec2 way = (pc.center - v_uv) * pc.part;
    uint n = clamp(uint(ceil(length(way * pc.size) / pc.spacing)) + 1u, pc.least, pc.most);
    vec3 sum = vec3(0.0);
    for (uint i = 0u; i < n; ++i) sum += clean(textureLod(u_picture, min(v_uv + way * (float(i) / float(n - 1u)), pc.limit), 0.0).rgb);
    o_color = vec4(sum / float(n), 1.0);
}
