#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
#extension GL_GOOGLE_include_directive : require
#include "surfaces.glsl"
#include "overhead.glsl"
layout(location = 0) out vec4 result;

float distance_at(ivec2 p) {
    return s.origin.w / max(1e-12, texelFetch(depth_image, p, 0).r);
}
float ground_at(ivec2 p) {                 // p: even
    return s.origin.w / max(1e-12, area.more.y > 1.0 ? texelFetch(ground_image, p >> 1, 0).r : texelFetch(depth_image, p, 0).r);
}

// Estimate the solid angle above the tangent plane. Three spokes, five steps, two texels of initial separation.
// The step in pixels is one twelfth of the projected radius. Four neighbours, which the enlargement brings together, look different ways.
// The game takes the ways from the first eight numbers of a standard generator (std::mt19937 with its own seed) and keeps them for good: a share
// of 120 degrees and of a step. Three of the four are nearly the same, so its shade lies to one side, and that is seen. rows: 1 where the
// picture's rows go down, else -1.
// The looks go in steps of two pixels, as in the game, whose search has a picture of half the size for each of the four neighbours.
// Past the edge of the picture a look goes on its way at the distance of the edge, as in the game. The edge itself lies nearer and
// would darken bumps and upright faces there.
float corner(ivec2 pixel, float z, vec3 normal, vec3 ray, float rows) {
    const vec3 kWays[4] = vec3[](vec3(-0.1351422, 0.9908262, 0.1354770), vec3(-0.3205309, 0.9472381, 0.8350086),
                                 vec3(0.9648405, 0.2628362, 0.9688678), vec3(-0.3355355, 0.9420276, 0.2210340));   // cosine, sine, first step
    vec3 way = kWays[((pixel.x & 2) >> 1) + (pixel.y & 2)];
    vec2 spacing = vec2(s.dx.w, s.dy.w) * (s.corners.x / (12.0 * z));
    vec2 dir = vec2(way.x, way.y * rows);
    ivec2 last = ivec2(s.area.xy) & ~1;
    float sum = 0.0;
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 5; ++j) {
            vec2 delta = 2.0 * round(dir * (1.0 + 0.5 * spacing * (float(j) + way.z)));
            ivec2 other = clamp(pixel + ivec2(delta), ivec2(0), last);
            float hit = ground_at(other);
            vec3 v = (s.dx.xyz * delta.x + s.dy.xyz * delta.y) * hit + ray * (hit - z);
            float d2 = max(dot(v, v), 1e-12);
            float above = max(0.0, dot(normal, v) * inversesqrt(d2) - s.corners.y);
            float falloff = max(0.0, 1.0 - d2 / (s.corners.x * s.corners.x));
            // People are absent from the game's depth here, so what they hide darkens as well. Where that is not known a possible hit needs its tag.
            if (above * falloff > 0.0 && (area.more.y > 0.0 || texelFetch(surface_image, other, 0).a < 0.5))
                sum += above * falloff;
        }
        dir = mat2(-0.5, 0.8660254, -0.8660254, -0.5) * dir;
    }
    float visible = max(0.0, 1.0 - sum * (2.0 / (15.0 * (1.0 - s.corners.y))));
    return s.corners.w * (1.0 - pow(visible, s.corners.z));
}

// Limit the sun's elevation when the angle with the receiver's principal axis is too small.
// Use the stored normal here. This avoids a derivative of depth across a silhouette.
vec3 shadow_direction(vec3 n) {
    vec3 a = abs(n);
    vec3 axis = a.y > max(a.x, a.z) ? vec3(0, sign(n.y), 0)
              : a.x >= a.z ? vec3(sign(n.x), 0, 0) : vec3(0, 0, sign(n.z));
    vec3 sun = s.light.xyz;
    float cosine = dot(axis, sun);
    if (cosine <= s.area.z) return sun;
    vec3 tangent = sun - cosine * axis;
    if (dot(tangent, tangent) < 1e-12) return sun;
    return s.area.z * axis + s.area.w * normalize(tangent);
}

// Perspective has reversed depth. The thickness and bias use the opposite projection,
// with the eye at zero depth. The infinite far plane drops the tiny near/far correction.
float compare_depth(float reversed) { return s.origin.w / max(1.0 - reversed, 1e-8); }

float shadow(ivec2 pixel, float z, vec3 n, vec3 ray, float phase) {
    vec3 segment = shadow_direction(n) * s.contact.x;
    vec3 forward = normalize(cross(s.dx.xyz, s.dy.xyz));
    forward *= sign(dot(forward, ray));
    float dz = dot(segment, forward), end_z = z + dz;
    if (end_z <= s.origin.w) return 0.0;
    vec3 shift = segment - ray * dz;
    vec2 offset = vec2(dot(shift, s.dx.xyz), dot(shift, s.dy.xyz)) * vec2(s.dx.w * s.dx.w, s.dy.w * s.dy.w) / end_z;
    ivec2 last = pixel;
    for (int i = 1; i <= int(s.light.w); ++i) {
        float t = (float(i) + phase) / s.light.w;
        vec2 q = floor(vec2(pixel) + 0.5 + offset * t);
        if (any(lessThan(q, vec2(0.0))) || any(greaterThan(q, s.area.xy))) break;
        if (ivec2(q) == last) continue;
        last = ivec2(q);
        float d = texelFetch(depth_image, last, 0).r;
        float test = compare_depth(mix(s.origin.w / z, s.origin.w / end_z, t)) + s.contact.z;
        float gap = compare_depth(d) - test;
        if (gap <= 0.0 || gap >= s.contact.y) continue;
        vec4 tag = texelFetch(surface_image, ivec2(q), 0);
        if (tag.a >= 0.5) continue;
        int caster = int(round(tag.b * 255.0)) >> 6;
        if (caster == 0 || (caster == 2 && s.fade.w != 0.0)) break;
        vec2 border = abs((q + 0.5) / (s.area.xy + 1.0) * 2.0 - 1.0) * 0.97;
        vec2 edge = clamp((border - 0.7) / 0.3, 0.0, 1.0);
        float fade = caster == 2 ? pow(clamp((z * length(ray) - s.fade.x) * s.fade.y, 0.0, 1.0), s.fade.z) : 1.0;
        return s.contact.w * (1.0 - min(1.0, dot(edge, edge)) * min(1.0, dot(edge, edge))) * fade;
    }
    return 0.0;
}

void main() {
    ivec2 pixel = 2 * ivec2(gl_FragCoord.xy);
    float z = distance_at(pixel);
    result = vec4(0.0, 0.0, min(z, 65504.0), 0.0);
    if (z >= 65504.0) return;
    vec4 surface = texelFetch(surface_image, pixel, 0);
    if (surface.a >= 0.5) {
        result.z = 0.0;   // no world receiver here
        return;
    }
    vec3 normal = decode_normal(surface.xy);
    vec3 ray = s.origin.xyz + s.dx.xyz * float(pixel.x) + s.dy.xyz * float(pixel.y);
    float phase = float(((pixel.x & 2) >> 1) + (pixel.y & 2)) * 0.25;
    if (s.corners.w > 0.0 && (int(round(surface.a * 255.0)) & 64) == 0)
        result.x = corner(pixel, z, normal, ray, sign(dot(cross(s.dx.xyz, s.dy.xyz), ray)));
    if (s.contact.w > 0.0) result.y = shadow(pixel, z, normal, ray, phase + 0.125);
}
