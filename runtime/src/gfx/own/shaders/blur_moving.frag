#version 450
#extension GL_GOOGLE_include_directive : require
// The camera's shutter: a point that moved is the mean of itself and of what lies further back on the way it came. Only what is farther away
// than the point counts, so nothing is spread over what moves behind it, and the sky and still things stay as they are.
#include "clean.glsl"
layout(location = 0) out vec4 o_color;
layout(set = 0, binding = 0) uniform sampler2D u_picture;   // linear
layout(set = 0, binding = 1) uniform sampler2D u_depth;     // 1 near, 0 the sky
layout(set = 0, binding = 2) uniform sampler2D u_motion;    // motion_out.glsl: where it was minus where it is, a share of the picture
layout(push_constant) uniform Push {                        // MovingPush in own_blurs.cpp
    ivec2 last;
    vec2 size;
    float share;
    uint points, frame;
} pc;
// Ways in a frame, as a length in shares of the picture: shorter ones than the first leave no trail, longer ones than the second no longer one. The
// game's limits: 2 and 100 pixels of 1920x1080, both ways together. As there they count for a frame however long it takes, so that a slow turn stays
// sharp at a high frame rate.
// The game takes 8 points however long the trail is. At the picture's full size they can lie 12 pixels apart: then the noise below is seen as rows of dots on hair
// and cloth. A long trail gets more of them, so many pixels apart.
const float kApart = 3.0;
const uint kMostTaken = 32u;
const float kLeast = 0.0021247, kMost = 0.106236, kSoon = 1e-4;

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 here = texelFetch(u_picture, p, 0);
    vec3 c = clean(here.rgb);
    o_color = vec4(c, here.a);                              // running.glsl
    vec2 way = texelFetch(u_motion, p, 0).rg;
    float depth = texelFetch(u_depth, p, 0).r;
    if (depth <= 0.0 || way.x >= 2.0) return;               // 2: it was nowhere in the last picture
    float size = length(way);
    if (!(size - kLeast >= kSoon)) return;
    vec2 trail = way * ((size > kMost ? (kMost - kLeast) / size : 1.0) * pc.share) * pc.size;
    if (dot(trail, trail) < 0.25) return;                   // half a pixel: nothing to see
    // Jorge Jimenez's interleaved gradient noise ("Next Generation Post Processing in Call of Duty: Advanced Warfare", SIGGRAPH 2014), moved each frame.
    float noise = fract(52.9829189 * fract(dot(gl_FragCoord.xy + 5.588238 * float(pc.frame), vec2(0.06711056, 0.00583715)))) - 0.5;
    uint points = max(pc.points, min(uint(ceil(length(trail) / kApart)) + 1u, kMostTaken));
    trail /= float(pc.points - 1u);                         // between two of the game's points. The first lies half of that away or more: these are on the same part of the way
    float apart = float(pc.points - 1u) / float(points - 1u);
    float n = 1.0 / apart;                                  // the point's own share stays as the game has it, also where few of the others count
    c *= n;
    for (uint i = 1u; i < points; ++i) {
        ivec2 q = clamp(ivec2(gl_FragCoord.xy + trail * (0.5 + (float(i) - 0.5 + noise) * apart)), ivec2(0), pc.last);
        if (texelFetch(u_depth, q, 0).r >= depth) continue;
        vec3 other = texelFetch(u_picture, q, 0).rgb;
        if (any(isnan(other)) || any(lessThan(other, vec3(-kBrightest)))) continue;   // no light at all: with few points it would be a hole
        c += clean(other);
        n += 1.0;
    }
    o_color = vec4(c / n, here.a);
}
