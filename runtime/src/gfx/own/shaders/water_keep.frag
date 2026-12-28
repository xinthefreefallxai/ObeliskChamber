#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
#extension GL_GOOGLE_include_directive : require
// Capture the forward picture before later fog, cloth and effects. The colour sees water,
// the depth used for the next search sees solid things only.
#include "frame.glsl"
#include "clean.glsl"
#include "lighting.glsl"
#include "fog.glsl"
layout(set = 3, binding = 6) uniform Fog { FogNumbers fog; };
layout(set = 3, binding = 7) uniform samplerCube place;
#define OWN_FOG fog
#define OWN_FOG_PLACE place
#include "fog.glsl"
layout(set = 3, binding = 2) uniform sampler2D forward_color;
layout(set = 3, binding = 3) uniform sampler2D solid;
layout(set = 3, binding = 5) uniform sampler2D forward_depth;
layout(std430, set = 3, binding = 9) readonly buffer Camera {
    vec4 middle, right, up;
} camera;
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 result;
void main() {
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    gl_FragDepth = texelFetch(solid, pixel, 0).r;
    float d = texelFetch(forward_depth, pixel, 0).r;
    vec3 color = texelFetch(forward_color, pixel, 0).rgb / max(lighting.scale.x, 1e-8);
    if (fog.away.w > 0.0 && d > 0.0 && d > camera.up.w) {
        vec2 xy = (v_uv * 2.0 - 1.0) * vec2(1, frame.jitter.w);
        vec3 way = (camera.middle.xyz + xy.x * camera.right.xyz + xy.y * camera.up.xyz) * (camera.right.w / max(d - camera.up.w, 1e-9));
        float far = length(way);
        if (far > 1e-4 && !isinf(far)) color = fog_by_distance_in_box(color, fog_way(way / far, far));
    }
    result = vec4(max(clean(color), vec3(0)), 1);
}
