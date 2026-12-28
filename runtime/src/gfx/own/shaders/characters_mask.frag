#version 450
#extension GL_GOOGLE_include_directive : require
#include "frame.glsl"
#define OWN_MIP_BIAS 0.0
#include "material.glsl"
#include "dots.glsl"
#include "characters_alpha.glsl"
layout(set = 2, binding = 0) uniform sampler2D scene_depth;
layout(location = 0) in vec3 v_world;
layout(location = 2) in vec2 v_uv;
layout(location = 4) flat in uvec4 v_surface;
layout(location = 10) flat in vec4 v_outline;
layout(location = 0) out float coverage;
void main() {
    if ((v_surface.w & 1u) != 0u && own_surface(v_surface.x, 0u, v_uv, vec4(0.0)).alpha < 0.5) discard;
    if (character_faded(v_surface.w, dot_step())) discard;
    uint side = uint(v_outline.y);
    float depth = texelFetch(scene_depth, ivec2(gl_FragCoord.xy), 0).r;
    // The dedicated map layer replaces a visible body. The ordinary mask
    // is drawn only behind scene depth. Later rows overwrite earlier ones.
    if ((side & 64u) != 0u) {
        if (gl_FragCoord.z < depth * 0.99999) discard;
    } else {
        if (gl_FragCoord.z > depth * 1.00001) discard;   // on some cards the last bits of the same place differ
        if (v_world.y >= v_outline.x + 0.01) side |= 8u;
    }
    coverage = float(side) / 255.0;
}
