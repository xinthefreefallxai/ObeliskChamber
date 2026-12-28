#version 450
// Our scene with the picture's exposure on it, twice: for the game to draw its marks on, and to know afterwards where it did (marks_off.frag).
layout(location = 0) out vec4 o_marks;
layout(location = 1) out vec4 o_before;
layout(push_constant) uniform Push { float exposure; } pc;   // 0: it is in the buffer
layout(std430, set = 0, binding = 0) readonly buffer Exposure { float measured; };
layout(set = 0, binding = 2) uniform sampler2D u_scene;
void main() {
    float e = pc.exposure > 0.0 ? pc.exposure : measured;
    if (!(e > 0.0 && e < 1e30)) e = 1.0;
    // Not more than the format holds: a mark that covers all takes 0 times what is there, and of something endless that is no number.
    o_marks = o_before = vec4(min(texelFetch(u_scene, ivec2(gl_FragCoord.xy), 0).rgb * e, vec3(64000.0)), 1.0);
}
