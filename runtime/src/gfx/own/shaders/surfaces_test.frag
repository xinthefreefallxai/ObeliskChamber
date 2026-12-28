#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
// Test only, used by gfx_own_surfaces.sunless_people.
layout(set = 0, binding = 0) uniform sampler2D surface_image;
layout(set = 0, binding = 1) uniform sampler2D shares_image;
layout(location = 0) out vec4 result;
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    float tag = texelFetch(surface_image, p, 0).a;
    if (tag < 0.5) discard;
    ivec4 line = ivec4(round(texelFetch(shares_image, p, 0) * 255.0));
    bool ok = round(tag * 255.0) == 159.0 && line == ivec4(31, 77, 159, 119);
    result = vec4(ok ? 0.5 : 0.0, 0.0, 0.0, 1.0);
}
