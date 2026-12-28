#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
#extension GL_GOOGLE_include_directive : require
// One tile of the copy for each instance. One that no water can look at becomes nothing.
#define MARKS_SET 0
#define MARKS_BINDING 1
#define MARKS_ACCESS readonly
#include "seen_marks.glsl"
void main() {
    ivec2 size = ivec2(marks.grid.xy), at = ivec2(gl_InstanceIndex % size.x, gl_InstanceIndex / size.x);
    ivec2 first = max(at - marks.around.xy, ivec2(0)), last = min(at + marks.around.xy, size - 1);
    bool any = false;
    for (int y = first.y; y <= last.y && !any; ++y)
        for (int x = first.x; x <= last.x && !any; ++x) any = marks.seen[y * size.x + x] != 0u;
    vec2 corner = vec2((at + ivec2(gl_VertexIndex & 1, gl_VertexIndex >> 1)) << marks.grid.z);
    gl_Position = any ? vec4(min(corner, marks.picture.zw) / marks.picture.xy * 2.0 - 1.0, 0.0, 1.0) : vec4(2.0, 2.0, 0.0, 1.0);
}
