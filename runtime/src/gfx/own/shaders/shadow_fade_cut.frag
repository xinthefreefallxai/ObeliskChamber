#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
// The same for one with holes of its own.
#extension GL_GOOGLE_include_directive : require
#include "material.glsl"
#include "shadow_dots.glsl"
layout(push_constant) uniform Fade { layout(offset = 56) float left; } fade;   // WorldShadows::Push
layout(location = 0) in vec2 v_uv;
layout(location = 1) flat in uint v_material;
void main() {
    if (fade.left < texel_step() || own_surface(v_material, 0u, v_uv, vec4(0.0)).alpha < 0.5) discard;
}
