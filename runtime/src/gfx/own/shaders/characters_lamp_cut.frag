#version 450
#extension GL_GOOGLE_include_directive : require
// The same for clothes and hair with holes. The game takes the picture of the holes as sharp as it is.
layout(push_constant) uniform Shadow { layout(offset = 48) vec4 lamp; } shadow;
layout(location = 2) flat in uint v_flags;
#define OWN_SHARPEST
#define OWN_MIP_BIAS -16.0
#include "material.glsl"
layout(location = 0) in vec2 v_uv;
layout(location = 1) flat in uint v_material;
layout(location = 4) in vec3 v_world;
void main() {
    gl_FragDepth = min(distance(v_world, shadow.lamp.xyz) * shadow.lamp.w, 1.0);
    // Someone who fades, dissolves or is made of light keeps a whole shadow here.
    if ((v_flags & 1u) != 0u && own_surface(v_material, 0u, v_uv, vec4(0.0)).alpha < 0.5) discard;
}
