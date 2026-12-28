#version 450
#extension GL_GOOGLE_include_directive : require
// SPDX-License-Identifier: GPL-3.0-or-later
// Where see-through people and the lines around them hide somebody who has the light of a side (characters_pulse.frag): it is not there, however much shows
// through. Written over the second picture of the surfaces, where the lowest bit says that. The same holes as in characters.glsl, but none for a clear texture.
// So does somebody of whom the world map shows only an outline, with the holes of characters_mask.frag.
// Not right: a line round see-through cloth that hangs under water is seen there, but takes no light, because the depth read here has the water in it.
#include "frame.glsl"
#define OWN_MIP_BIAS 0.0
#include "material.glsl"
#include "dots.glsl"
#include "characters_alpha.glsl"
#define CHARACTER_SET 3
#include "characters_extras.glsl"
layout(set = 2, binding = 0) uniform sampler2D scene_depth;
layout(location = 2) in vec2 v_uv;
layout(location = 4) flat in uvec4 v_surface;
layout(location = 5) flat in uint v_id;
layout(location = 10) flat in vec4 v_outline;
layout(location = 0) out vec4 o_shares;
void main() {
    bool bare = (v_surface.w & 6u) == 0u && (uint(v_outline.y) & 64u) != 0u;
    if ((v_surface.w & 1u) != 0u && (bare || (v_surface.w & 4u) != 0u) && own_surface(v_surface.x, 0u, v_uv, vec4(0.0)).alpha < 0.5) discard;   // a line round cloth with holes
    if (character_faded(v_surface.w, dot_step())) discard;
    if (v_surface.x != kNoMaterial && uint(extras[v_id].tattoo.w) == 2u && light_hole(uvec2(gl_FragCoord.xy / max(frame.eye.w, 1.0)))) discard;
    if (gl_FragCoord.z < texelFetch(scene_depth, ivec2(gl_FragCoord.xy), 0).r * 0.99999) discard;   // something solid is before it
    o_shares = vec4(1.0 / 255.0, 0.0, 0.0, 0.0);
}
