#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
#extension GL_GOOGLE_include_directive : require
// Trace the reflected view only on the water mesh, with the same moving normals used to shade it.
#include "frame.glsl"
#include "lighting.glsl"
#include "mirror.glsl"
#include "clear.glsl"
layout(location = 0) in vec3 v_world;
layout(location = 1) in vec3 v_normal;
layout(location = 2) in vec2 v_uv;
layout(location = 3) in vec4 v_uv2;
layout(location = 6) in vec4 v_tangent;
layout(location = 0) out vec4 o_color;
const float kPi = 3.14159265;

#include "fog.glsl"
layout(set = 3, binding = 7) uniform samplerCube ray_place;
layout(set = 3, binding = 6) uniform Fog { FogNumbers fog; };
#define OWN_FOG fog
#define OWN_FOG_PLACE ray_place
#include "fog.glsl"
#include "clean.glsl"
#include "water_trace.glsl"
#include "material.glsl"
#include "water_waves.glsl"

void main() {
    // Sample before any discard so that the derivatives include the current at the water's own scale.
    Look l = clear.looks[push.look];
#include "water_normal.glsl"
    // Reduce the solid depth only at covered samples. The depth attachment also
    // rejects a lower sheet when it happens to be drawn after the upper one.
    vec2 uv = clamp(ray_uv(to_clip(v_world)), 0.5 * frame.screen.zw, rays.size.xy);
    if (gl_FragCoord.z < textureLod(behind_depth, uv, 0.0).r) discard;
    // A sheet that has faded out before the camera must not hide the reflection of the water seen through it. The limit is that of
    // clear_water.frag, which also counts the shore. Here a thin shore keeps its rays: nothing is seen of them there.
    if (left_near(l.whole, l.fades_near, clear.near_fade.xy, distance(v_world, frame.eye.xyz), uv.x) < 0.01) discard;
    o_color = reflect_water(v_world, n, flat_normal, to_eye);
}
