#version 450
#extension GL_GOOGLE_include_directive : require
// A solid object of the world that moved: its transform now and in the last frame, or that was not there then.
#include "motion_vertex.glsl"
layout(location = 0) in vec4 a_position;
struct Mover { vec4 now[3], before[3]; uint dots, pad[3]; };
layout(std430, set = 1, binding = 0) readonly buffer Movers { Mover movers[]; };
void main() {
    Mover m = movers[gl_InstanceIndex];
    vec4 p = vec4(a_position.xyz, 1.0);
    vec3 now = vec3(dot(m.now[0], p), dot(m.now[1], p), dot(m.now[2], p));
    if (was_there(m.before[0], m.before[1], m.before[2])) motion_position(now, vec3(dot(m.before[0], p), dot(m.before[1], p), dot(m.before[2], p)));
    else motion_new(now);
    v_dots = m.dots;
}
