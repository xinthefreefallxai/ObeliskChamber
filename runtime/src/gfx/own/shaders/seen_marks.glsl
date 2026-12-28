// SPDX-License-Identifier: GPL-3.0-or-later
// The tiles of the picture in which water is seen that bends the scene behind it (own_seen_copy.cpp).
layout(std430, set = MARKS_SET, binding = MARKS_BINDING) MARKS_ACCESS buffer SeenMarks {
    uvec4 grid;           // columns, rows, a tile's size as a power of two
    ivec4 around;         // xy: how many tiles further than its own a pixel may look
    vec4 picture;         // the size of the image, and of the part that is shown
    uint seen[];          // row by row, 1: yes
} marks;
