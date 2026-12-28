#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
#extension GL_GOOGLE_include_directive : require
#include "spots.glsl"
layout(location = 0) flat out int instance;

void main() {
    instance = gl_InstanceIndex;
    int i = gl_VertexIndex;
    // Back faces cover the part of the box in view even when the eye is inside.
    // An outward-facing unit cube. Bit 0 is X, 1 is Y and 2 is Z.
    const int corners[36] = int[](0, 4, 2, 2, 4, 6, 1, 3, 5, 5, 3, 7,
                                  0, 1, 4, 4, 1, 5, 2, 6, 3, 3, 6, 7,
                                  0, 2, 1, 1, 2, 3, 4, 5, 6, 6, 5, 7);
    if ((frame.jitter.w < 0.0) != (boxes[instance].mirrored != 0u)) i += 2 - 2 * (i % 3);
    int c = corners[i];
    vec4 q = vec4(vec3(c & 1, (c >> 1) & 1, c >> 2) - vec3(0.5, 1, 0.5), 1);
    vec3 place = vec3(dot(boxes[instance].world[0], q), dot(boxes[instance].world[1], q), dot(boxes[instance].world[2], q));
    vec4 h = to_clip(place);
    h.y *= frame.jitter.w;
    // The view can be a part of the picture, as in a split one.
    vec2 xy = (h.xy + h.w) * frame.screen.xy / target.size - h.w;
    gl_Position = vec4(xy, 0.5 * h.w, h.w);
}
