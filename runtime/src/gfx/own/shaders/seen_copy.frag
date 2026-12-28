#version 450
// The scene's colour as it is, for the water that lies over it (own_seen_copy.h).
layout(set = 0, binding = 0) uniform sampler2D scene;
layout(location = 0) out vec4 o_color;
void main() { o_color = texelFetch(scene, ivec2(gl_FragCoord.xy), 0); }
