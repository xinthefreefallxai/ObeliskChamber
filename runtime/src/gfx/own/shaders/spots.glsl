// SPDX-License-Identifier: GPL-3.0-or-later
#include "frame.glsl"
// The same world ray as in the corner search.
layout(push_constant) uniform Target { vec4 dx, dy, origin; vec2 size; } target;
struct Spot {
    vec4 world[3];
    vec4 box[3];
    vec4 uv;
    uint picture;
    float strength;
    uint mirrored;
};
layout(std430, set = 2, binding = 1) readonly buffer Boxes { Spot boxes[]; };
