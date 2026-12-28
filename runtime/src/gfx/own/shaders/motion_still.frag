#version 450
// What is seen through that window stays where it is on the screen, however the camera turns. The window is not in the scene's depth and hides
// what is behind it, so the motion there would be that of the ground behind it, or the sky's.
layout(set = 0, binding = 1) uniform sampler2D u_depth;
layout(location = 0) out vec2 o_motion;
void main() {
    if (gl_FragCoord.z < texelFetch(u_depth, ivec2(gl_FragCoord.xy), 0).r) discard;
    o_motion = vec2(0.0);
}
