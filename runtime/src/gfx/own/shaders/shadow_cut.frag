#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
#extension GL_GOOGLE_include_directive : require
#include "material.glsl"
layout(location = 0) in vec2 v_uv;
layout(location = 1) flat in uint v_material;
void main() {
    if (own_surface(v_material, 0u, v_uv, vec4(0.0)).alpha < 0.5) discard;
}
