#version 450
// The game's picture of where people are, made from ours. Of its four numbers the game's markers and health bars ask for the last two.
layout(location = 0) out vec4 o_mask;
layout(push_constant) uniform Push { vec2 scale; } pc;   // texels of ours for one of the game's
layout(set = 0, binding = 1) uniform sampler2D u_surfaces;
void main() {
    ivec2 at = min(ivec2(gl_FragCoord.xy * pc.scale), textureSize(u_surfaces, 0) - 1);
    o_mask = texelFetch(u_surfaces, at, 0).a >= 0.5 ? vec4(0.0, 0.0, 1.0, 1.0) : vec4(0.0);
}
