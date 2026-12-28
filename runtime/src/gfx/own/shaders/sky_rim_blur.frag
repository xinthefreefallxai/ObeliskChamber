#version 450
// One direction of a blur (own_sky_rim.cpp): nine texels of a bell curve with five reads, as linear filtering gives two at once.
// The places and weights are those of Daniel Rakos' article "Efficient Gaussian blur with linear sampling" (2010); the game has them too.
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
layout(set = 1, binding = 0) uniform sampler2D u_from;
layout(push_constant) uniform Push { vec2 step; } pc;
void main() {
    vec2 a = pc.step * (18.0 / 13.0), b = pc.step * (42.0 / 13.0);
    o_color = textureLod(u_from, v_uv, 0.0) * (84.0 / 370.0)
            + (textureLod(u_from, v_uv - a, 0.0) + textureLod(u_from, v_uv + a, 0.0)) * (117.0 / 370.0)
            + (textureLod(u_from, v_uv - b, 0.0) + textureLod(u_from, v_uv + b, 0.0)) * (26.0 / 370.0);
}
