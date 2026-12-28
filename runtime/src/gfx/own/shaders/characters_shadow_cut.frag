#version 450
#extension GL_GOOGLE_include_directive : require
layout(location = 2) flat in uint v_flags;
layout(push_constant) uniform Cut { layout(offset = 48) float bias; float person; } cut;   // person: 1 in the fine map of one
#define OWN_MIP_BIAS ((v_flags & 16u) != 0u ? 0.0 : cut.bias)
#include "material.glsl"
#include "characters_alpha.glsl"
#define CHARACTER_SET 0
#include "characters_extras.glsl"
layout(location = 0) in vec2 v_uv;
layout(location = 1) flat in uint v_material;
layout(location = 3) flat in uint v_extra;
layout(location = 4) in vec3 v_world;
layout(location = 5) in vec3 v_position_raw;
layout(location = 6) in vec3 v_normal_raw;
#include "shadow_dots.glsl"
void main() {
    // Someone who fades keeps a whole shadow in the sun's maps, but for the shapes of which the game says otherwise (4: there are no lines here). In the fine
    // map of their own it always goes with them.
    if (((v_flags & 20u) != 0u || cut.person != 0.0) && character_faded(v_flags, texel_step())) discard;
    dissolve_cut(v_extra, v_position_raw, v_normal_raw, v_world);
    if (uint(extras[v_extra].tattoo.w) == 2u && light_hole(uvec2(gl_FragCoord.xy))) discard;   // made of light
    if ((v_flags & 1u) != 0u && own_surface(v_material, 0u, v_uv, vec4(0.0)).alpha < 0.5) discard;
}
