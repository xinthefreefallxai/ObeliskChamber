#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
#extension GL_GOOGLE_include_directive : require
#include "surfaces.glsl"
#include "overhead.glsl"
layout(location = 0) out vec4 result;

// Inverse depth is linear across a plane. Prefer the smaller one-sided step at an edge.
float slope(ivec2 p, ivec2 axis, float d) {
    float a = d - texelFetch(depth_image, max(ivec2(0), p - axis), 0).x;
    float b = texelFetch(depth_image, min(ivec2(s.area.xy), p + axis), 0).x - d;
    if (any(lessThan(p - axis, ivec2(0)))) return b;
    if (any(greaterThan(p + axis, ivec2(s.area.xy)))) return a;
    return abs(a) < abs(b) ? a : b;
}

// The weight of a sample at the distance z where a plane through the receiver has this inverse depth.
// Guess: eight pixel footprints. Even a narrow lens needs room for rounding a half-float
// distance (relative error below 1/1024). Leave at least three quarters of a true plane's weight.
float on_plane(float predicted, float z) {
    return max(0.0, 1.0 - abs(predicted * z - s.origin.w) * min(2048.0, min(s.dx.w, s.dy.w)) * (0.125 / s.origin.w));
}

// The four samples next to the pixel, corner and contact.
vec2 nearby(ivec2 pixel, float depth, bool corners) {
    ivec2 start = (pixel - 1) >> 1;
    ivec2 q[4];
    vec3 taps[4];
    vec2 peak = vec2(0.0);
    for (int i = 0; i < 4; ++i) {
        q[i] = clamp(start + ivec2(i & 1, i >> 1), ivec2(0), ivec2(s.area.xy) >> 1);
        vec4 sample_loss = texelFetch(shade_image, q[i], 0);
        taps[i] = vec3(corners ? sample_loss.r : 0.0, sample_loss.gb);
        peak = max(peak, taps[i].xy);
    }
    if (max(peak.x, peak.y) == 0.0) return vec2(0.0);
    vec2 step_z = vec2(slope(pixel, ivec2(1, 0), depth), slope(pixel, ivec2(0, 1), depth));
    float z = s.origin.w / depth;
    vec3 sum = vec3(0.0);
    vec2 nearest = vec2(0.0);
    float best = 1e30;
    for (int i = 0; i < 4; ++i) {
        vec3 a = taps[i];
        if (a.z <= 0.0) continue;
        float weight = on_plane(depth + dot(vec2(2 * q[i] - pixel), step_z), a.z);
        sum += vec3(a.xy, 1.0) * weight;
        if (abs(z - a.z) < best) {
            best = abs(z - a.z);
            nearest = a.xy;
        }
    }
    return sum.z > 0.0 ? sum.xy / sum.z : nearest;
}

// The game finds the shade of a corner at every pixel and lays two blurs over it, each seven pixels wide, so that a thin groove becomes an even grey. Ours
// has a sample for one pixel of four. Four reads here, each of which the sampler blends from four samples, are nearly as wide: a quarter, a half and a
// quarter to a side for a pixel with a sample of its own, else 5, 11, 11 and 5 of 32. Both weigh the search's four ways, which lie side by side, the same.
// A read across an edge has a distance that lies on no plane, and does not count.
float corner_loss(ivec2 pixel, float depth) {
    vec2 centre = vec2(pixel) * 0.5 + 0.5, texel = 1.0 / vec2(textureSize(shade_image, 0));
    vec2 aside = vec2((pixel.x & 1) == 0 ? 0.5 : 0.8125, (pixel.y & 1) == 0 ? 0.5 : 0.8125);
    vec2 taps[4];
    float peak = 0.0;
    for (int i = 0; i < 4; ++i) {
        taps[i] = textureLod(shade_image, (centre + aside * vec2((i & 1) * 2 - 1, (i >> 1) * 2 - 1)) * texel, 0.0).rb;
        peak = max(peak, taps[i].x);
    }
    if (peak == 0.0) return 0.0;
    vec2 step_z = vec2(slope(pixel, ivec2(1, 0), depth), slope(pixel, ivec2(0, 1), depth));
    vec2 sum = vec2(0.0);
    for (int i = 0; i < 4; ++i)
        sum += vec2(taps[i].x, 1.0) * on_plane(depth + dot(2.0 * aside * vec2((i & 1) * 2 - 1, (i >> 1) * 2 - 1), step_z), taps[i].y);
    return sum.y > 0.25 ? sum.x / sum.y : nearby(pixel, depth, true).x;
}

void main() {
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    vec4 surface = texelFetch(surface_image, pixel, 0);
    int tag = int(round(surface.a * 255.0));
    if (tag >= 128) discard;
    float depth = texelFetch(depth_image, pixel, 0).x;
    if (depth <= 0.0) discard;
    vec2 loss = vec2(0.0);
    if (s.contact.w > 0.0) loss.y = nearby(pixel, depth, false).y;   // no blur in the game
    if (s.corners.w > 0.0 && (tag & 64) == 0) loss.x = corner_loss(pixel, depth);
    loss.x = max(loss.x, float(tag & 63) / 63.0);
    if (area.more.x > 0.0) loss.x = max(loss.x, texelFetch(spots_image, pixel, 0).r);   // leaves that refuse corners still take spots
    if (area.height.w > 0.0) {
        // Sample at the exact receiver. The two layers may change within a single enlargement footprint.
        vec3 ray = s.origin.xyz + s.dx.xyz * float(pixel.x) + s.dy.xyz * float(pixel.y);
        float open = baked_visibility(ray * (s.origin.w / depth), decode_normal(surface.xy));
        loss.x = 1.0 - (1.0 - loss.x) * open;
    }
    // Only take the additional loss needed for min(map * cloud, contact) from the already shaded sun.
    float shadow = float(int(round(surface.b * 255.0)) & 63) / 63.0;
    loss.y = max(0.0, loss.y - shadow) / max(1.0 - shadow, 1e-6);
    if (max(loss.x, loss.y) <= 0.0) discard;
    vec4 shares = texelFetch(shares_image, pixel, 0);
    result = vec4((1.0 - shares.rgb * loss.x) * (1.0 - shares.a * loss.y), 1.0);
}
