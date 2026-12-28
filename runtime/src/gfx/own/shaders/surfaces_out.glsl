// SPDX-License-Identifier: GPL-3.0-or-later
// Extra outputs of the solid pass. Bending scenery receives shadows like rigid scenery. People are absent from the depth used for these shadows.
layout(location = 1) out vec4 o_surface;
layout(location = 2) out vec4 o_shares;

// Three colour channels with nine bits each and the exponent they share, as in VK_FORMAT_E5B9G9R9_UFLOAT_PACK32.
uint shared_exponent(vec3 color) {
    color = clamp(color, vec3(0.0), vec3(65408.0));
    float top = max(color.r, max(color.g, color.b));
    if (!(top > 1e-9)) return 0u;
    int e = max(int(floatBitsToUint(top) >> 23) - 127, -16) + 1;
    if (floor(top * exp2(float(9 - e)) + 0.5) > 511.0) ++e;
    uvec3 part = uvec3(floor(color * exp2(float(9 - e)) + 0.5));
    return part.r | part.g << 9 | part.b << 18 | uint(e + 15) << 27;
}

vec2 folded(vec3 n) {
    n /= max(dot(abs(n), vec3(1.0)), 1e-8);
    return n.z < 0.0 ? (1.0 - abs(n.yx)) * mix(vec2(-1.0), vec2(1.0), greaterThanEqual(n.xy, vec2(0.0))) : n.xy;
}

// What the lines inside figures (own_lines.cpp) and the light that marks a unit (characters_pulse.frag) are made of: the normal with
// what its picture adds, as on cloth in the game, the width in sixteenths of a 1080th of the
// height, the number of the part from 1 on (what the figure has, to a quarter: the order stays), and the colour of a line that begins here. Whole numbers, not to be filtered.
void write_figure(vec3 normal, float width, float part, vec3 line) {
    vec2 n = folded(normal);
    float wide = width > 0.0 ? clamp(round(width * 16.0), 1.0, 63.0) : 0.0;
    o_surface = vec4(2.0 * round((n.x * 0.5 + 0.5) * 127.0), round((n.y * 0.5 + 0.5) * 255.0), wide, 129.0 + round(clamp(part, 0.0, 1.0) * 62.0)) / 255.0;
    o_shares = unpackUnorm4x8(shared_exponent(line) & ~1u);
}
// The hull round a figure changes nothing of what lies under it but that it is a person's now (PipelineDesc::over_surfaces). So 128 is left where nobody
// is under it. The lowest bit of its colour tells it from a body.
void write_hull(vec3 line) {
    o_surface = vec4(0.0, 0.0, 0.0, 128.0 / 255.0);
    o_shares = unpackUnorm4x8(shared_exponent(line) | 1u);
}

void write_surface(Surface s, uint index, bool person, vec3 around, vec4 sun, vec3 received, vec3 whole, float visibility) {
    vec2 n = folded(s.normal);
    uint flags = 0u;
#ifdef OWN_MATERIAL_FLAGS
    if (!person && index != kNoMaterial) flags = materials[index].flags;
#endif
    // B: six bits of sun shadow and two for the short-shadow caster. A: capsule loss, skip corners, person.
    // Ordered 4x4 rounding breaks up steps in broad shadows. Keep the endpoints exact and the flag bits independent.
    ivec2 p = ivec2(gl_FragCoord.xy);
    int a = p.x ^ p.y;
    float threshold = (float(8 * (a & 1) + 4 * (p.y & 1) + (a & 2) + ((p.y >> 1) & 1)) + 0.5) / 16.0;
    float shadow = floor(clamp(1.0 - sun.a, 0.0, 1.0) * 63.0 + threshold) + float((flags >> 1) & 3u) * 64.0;
    float mask = floor(clamp(1.0 - visibility, 0.0, 1.0) * 63.0 + threshold) + float(flags & 1u) * 64.0 + (person ? 128.0 : 0.0);
    float x = 2.0 * round((n.x * 0.5 + 0.5) * 127.0);
#ifdef OWN_MATERIAL_HIDES_PEOPLE
    x += float((flags & OWN_MATERIAL_HIDES_PEOPLE) != 0u);
#endif
    o_surface = vec4(x / 255.0, n.y * 0.5 + 0.5, shadow / 255.0, mask / 255.0);
    // Only the denominator includes glow and accents. The rate affects the sun and lamps, the tint all received light.
    vec3 eligible = mix(around, received, frame.working[0].w) * (1.0 - frame.working[1].w * s.color);
    const vec3 brightness = vec3(0.2126, 0.7152, 0.0722);
    o_shares = person ? vec4(0.0) : vec4(eligible, dot(sun.rgb, brightness)) / max(vec4(whole, dot(whole, brightness)), vec4(1e-8));
}
