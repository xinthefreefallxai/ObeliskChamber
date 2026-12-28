#version 450
#extension GL_GOOGLE_include_directive : require
// A window onto a picture that fills the screen (clear_picture.frag), for its motion.
#include "frame.glsl"
layout(location = 0) in vec4 a_position;
layout(std430, set = 1, binding = 0) readonly buffer Windows { vec4 rows[]; };   // three of each: object to world
void main() {
    int at = 3 * gl_InstanceIndex;
    vec4 p = vec4(a_position.xyz, 1.0);
    gl_Position = to_clip(vec3(dot(rows[at], p), dot(rows[at + 1], p), dot(rows[at + 2], p)));
}
