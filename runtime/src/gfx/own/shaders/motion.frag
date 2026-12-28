#version 450
#extension GL_GOOGLE_include_directive : require
// The motion of a thing that moved by itself. It is drawn without its material, so only where it is what the scene's depth shows: not in
// the holes of a cut-out surface, and not behind something. Two levels of detail of a thing are too close to each other for that: each keeps to its dots.
#include "frame.glsl"
#include "motion_out.glsl"
#include "dots.glsl"
layout(set = 0, binding = 1) uniform sampler2D u_depth;
layout(location = 0) in vec3 v_now;      // clip x, y, w with the jitter
layout(location = 1) in vec3 v_before;   // without
layout(location = 2) flat in uint v_dots;
layout(location = 0) out vec2 o_motion;
void main() {
    float seen = texelFetch(u_depth, ivec2(gl_FragCoord.xy), 0).r;
    if (abs(gl_FragCoord.z - seen) > 5e-4 * seen || lost_dot(v_dots, 1.0)) discard;
    o_motion = motion_of(v_now.xy / v_now.z - frame.jitter.xy, v_before);
}
