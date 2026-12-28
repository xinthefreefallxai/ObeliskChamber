#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
// The light that marks a unit's side, laid over water, sheets of fog, early effects and the finished fog, as in the game, so that it reaches legs in water
// too. It lies over the lines inside the figure as well. Until this can be drawn the people's own shader adds it (character_rim in characters.glsl), below all
// that. A see-through cape takes it from whom it hides: characters_veil.frag.
layout(set = 0, binding = 0) uniform sampler2D u_surface;  // on people: the normal, with folds and bumps; the pattern in the two high bits of b and bit 6 of a
layout(std430, set = 0, binding = 1) readonly buffer Exposure { float exposure; };
layout(set = 0, binding = 2) uniform sampler2D u_color;    // on people: the lowest bit is set on the hull round them and on what a see-through part hides, which have no such light
layout(push_constant) uniform Pulse { vec4 forward; } pc;  // the camera's axis in the world; w: how strong the light is now
layout(location = 0) out vec4 o_color;

void main() {
    vec4 surface = texelFetch(u_surface, ivec2(gl_FragCoord.xy), 0);
    uvec2 tag = uvec2(round(surface.ba * 255.0));         // a is 128 on the line beside a figure, and the rest is the wall's
    uint pattern = (tag.x >> 6) | ((tag.y & 64u) >> 4);
    bool hull = (packUnorm4x8(texelFetch(u_color, ivec2(gl_FragCoord.xy), 0)) & 1u) != 0u;
    if (tag.y <= 128u || hull || pattern == 0u || pattern > 5u || exposure <= 0.0) {
        discard;
        return;
    }
    vec2 e = vec2(float(uint(round(surface.r * 255.0)) >> 1) / 127.0, surface.g) * 2.0 - 1.0;   // the lowest bit is not of the normal
    vec3 n = vec3(e, 1.0 - abs(e.x) - abs(e.y));
    n.xy -= sign(n.xy) * max(-n.z, 0.0);
    float edge = 1.0 - min(1.0, abs(dot(pc.forward.xyz, normalize(n))));
    const vec3 colors[5] = vec3[5](vec3(0, 0, 1), vec3(1, 0, 0), vec3(1, 1, 0), vec3(0, 1, 0), vec3(0, 1, 1));
    o_color = vec4(min(colors[min(pattern, 5u) - 1u] * (edge * pc.forward.w / exposure), vec3(65000.0)), 0.0);
}
