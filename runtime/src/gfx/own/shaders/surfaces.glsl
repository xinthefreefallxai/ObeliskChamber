// SPDX-License-Identifier: GPL-3.0-or-later
// Both passes work in texels, with row direction and lens shift already in the ray.
layout(push_constant) uniform SurfacePush {
    vec4 dx, dy, origin;   // xyz: ray per pixel and the ray at (0,0); w: focal lengths in pixels and near distance
    vec4 area;             // last visible pixel, cosine and sine of the minimum light angle
    vec4 corners;          // radius, bias, power, strength
    vec4 light;            // towards the sun, number of steps
    vec4 contact;          // length, thickness, bias and opacity
    vec4 fade;             // start, inverse range, power, exclude grass
} s;
layout(set = 0, binding = 0) uniform sampler2D depth_image;
layout(set = 0, binding = 1) uniform sampler2D surface_image;
layout(set = 0, binding = 2) uniform sampler2D shares_image;
layout(set = 0, binding = 3) uniform sampler2D shade_image;
layout(set = 0, binding = 7) uniform sampler2D ground_image;  // every other pixel of the depth without people, if area.more.y says so
layout(set = 0, binding = 6) uniform sampler2D spots_image;   // of the full size, like the game's: the pictures have thin lines

vec3 decode_normal(vec2 encoded) {
    encoded.x = float(int(round(encoded.x * 255.0)) >> 1) / 127.0;   // low bit reserved for silhouettes
    vec2 p = encoded * 2.0 - 1.0;
    vec3 n = vec3(p, 1.0 - abs(p.x) - abs(p.y));
    n.xy -= sign(n.xy) * max(-n.z, 0.0);
    return normalize(n);
}
