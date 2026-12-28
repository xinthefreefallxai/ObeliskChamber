#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
#extension GL_GOOGLE_include_directive : require
// Marks the tile of every pixel that the depth lets through.
layout(early_fragment_tests) in;
#define MARKS_SET 3
#define MARKS_BINDING 9
#define MARKS_ACCESS
#include "seen_marks.glsl"
void main() {
    uvec2 at = uvec2(gl_FragCoord.xy) >> marks.grid.z;
    uint i = at.y * marks.grid.x + at.x;
    if (marks.seen[i] == 0u) marks.seen[i] = 1u;   // all write the same, and most need not
}
