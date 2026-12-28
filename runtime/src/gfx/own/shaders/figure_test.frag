#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
// Test only, used by gfx_own_renderer.lines_in_figures: the eight bytes of one pixel of both surface pictures as 64 columns, a bit each.
layout(set = 0, binding = 0) uniform sampler2D surface_image;
layout(set = 0, binding = 1) uniform sampler2D shares_image;
layout(location = 0) out vec4 result;
void main() {
    const ivec2 at = ivec2(16, 32);
    int bit = int(gl_FragCoord.x);
    uvec4 bytes = uvec4(round((bit < 32 ? texelFetch(surface_image, at, 0) : texelFetch(shares_image, at, 0)) * 255.0));
    result = vec4(vec3((bytes[bit / 8 % 4] >> (bit % 8) & 1u) * 1000.0), 1.0);
}
