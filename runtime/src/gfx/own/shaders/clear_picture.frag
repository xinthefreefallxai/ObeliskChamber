#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
#extension GL_GOOGLE_include_directive : require
// A window onto a picture that fills the screen: the backdrop of a room that is not built. It gives off its own light.
#include "frame.glsl"
#include "clear.glsl"
#include "material.glsl"
layout(location = 0) out vec4 o_color;
void main() {
    Look l = clear.looks[push.look];
    if (l.waves == 0u) { discard; return; }   // discard goes on as a helper and would read a texture nobody set
    vec2 at = gl_FragCoord.xy * frame.screen.zw;
    if (frame.jitter.w > 0.0) at.y = 1.0 - at.y;   // its first row belongs to the top
    o_color = vec4(to_working(textureLod(textures[nonuniformEXT(l.waves)], at, 0.0).rgb) * l.shallow.rgb, 1.0);
}
