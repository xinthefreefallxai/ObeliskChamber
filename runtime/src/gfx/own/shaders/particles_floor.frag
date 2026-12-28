// Where a particle was that can take light away: with VK_BLEND_OP_MAX nothing stays below 0.
#version 450
layout(location = 0) out vec4 o_color;
void main() { o_color = vec4(0.0); }
