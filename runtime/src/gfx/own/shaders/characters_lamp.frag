#version 450
// How far from the lamp somebody is, as a share of its reach (lamp_shadow.glsl).
layout(push_constant) uniform Shadow { layout(offset = 48) vec4 lamp; } shadow;
layout(location = 4) in vec3 v_world;
void main() { gl_FragDepth = min(distance(v_world, shadow.lamp.xyz) * shadow.lamp.w, 1.0); }
