#version 450
#extension GL_GOOGLE_include_directive : require
// The motion of everything that stands still: from its depth and the two cameras. The sky is at depth 0, which is a direction.
#include "frame.glsl"
#include "motion_out.glsl"
layout(set = 0, binding = 1) uniform sampler2D u_depth;
layout(push_constant) uniform Push { vec4 back[4]; } push;   // rows: this frame's clip space, jitter included, to the last frame's without
layout(location = 0) out vec2 o_motion;
void main() {
    vec2 uv = gl_FragCoord.xy * frame.screen.zw;
    vec4 p = vec4((uv * 2.0 - 1.0) * vec2(1.0, frame.jitter.w), texelFetch(u_depth, ivec2(gl_FragCoord.xy), 0).r, 1.0);
    o_motion = motion_of(p.xy - frame.jitter.xy, vec3(dot(push.back[0], p), dot(push.back[1], p), dot(push.back[3], p)));
}
