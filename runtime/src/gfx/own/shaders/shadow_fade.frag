#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
// The sun's shadow of a thing that fades and takes its shadow with it.
#extension GL_GOOGLE_include_directive : require
#include "shadow_dots.glsl"
layout(push_constant) uniform Fade { layout(offset = 56) float left; } fade;   // WorldShadows::Push
void main() {
    if (fade.left < texel_step()) discard;
}
