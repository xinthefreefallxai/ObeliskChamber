#version 450
// What the game drew on marks_on.frag's picture goes into our scene, without the exposure. Where it drew nothing our scene stays as it is, to the last bit.
layout(location = 0) out vec4 o_color;
layout(push_constant) uniform Push { float exposure; } pc;   // as there
layout(std430, set = 0, binding = 0) readonly buffer Exposure { float measured; };
layout(set = 0, binding = 3) uniform sampler2D u_marks;
layout(set = 0, binding = 4) uniform sampler2D u_before;
void main() {
    ivec2 at = ivec2(gl_FragCoord.xy);
    vec3 marks = texelFetch(u_marks, at, 0).rgb;
    if (marks == texelFetch(u_before, at, 0).rgb) discard;
    marks = mix(marks, vec3(0.0), isnan(marks));
    float e = pc.exposure > 0.0 ? pc.exposure : measured;
    if (!(e > 0.0 && e < 1e30)) e = 1.0;
    // Something bright that is drawn on a scene with a small exposure would be more than the scene's format holds.
    o_color = vec4(min(marks / e, vec3(60000.0)), 1.0);
}
