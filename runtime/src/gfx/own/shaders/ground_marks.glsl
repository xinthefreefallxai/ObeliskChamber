// SPDX-License-Identifier: GPL-3.0-or-later
// A fragment already has a world point here. Project the moving boxes onto the material before
// its light is evaluated. Their glow has two units, so it is added separately after lighting.
// The derivatives must be taken before the alpha test, including at a cut-out edge.
// Leave the registers and texture reads out of the ordinary solid pipelines.
layout(constant_id = 0) const bool project_marks = false;
struct MarkGradients { vec3 dx, dy; };
MarkGradients mark_gradients(vec3 world) {
#ifndef OWN_NO_TEXTURES
    if (project_marks) return MarkGradients(dFdx(world), dFdy(world));
#endif
    return MarkGradients(vec3(0), vec3(0));
}
#ifndef OWN_NO_TEXTURES
layout(std430, set = 2, binding = 15) readonly buffer MarkData {
    uvec4 grid;        // columns, rows, words per tile, boxes
    uint data[];       // GroundMark records followed by the tiles
} marks;

// Packed rows match GroundMark. Reuse the particle combiner with the mark's own picture selection.
const uint kRecord = 40u;
uvec4 mark_words(uint i) {
    return uvec4(marks.data[i], marks.data[i+1], marks.data[i+2], marks.data[i+3]);
}
vec4 mark_values(uint i) { return uintBitsToFloat(mark_words(i)); }

struct MarkImage { uint number, flags; };
struct MarkLook {
    MarkImage picture[2];
    uvec2 color_input, alpha_input;
    uint color_from, alpha_from;
    uvec3 color_mix, alpha_mix;
};
MarkLook current_mark;
vec2 mark_dx, mark_dy;
vec4 mark_sample(uint id, vec2 uv) {
    return textureGrad(textures[nonuniformEXT(id)], uv, mark_dx, mark_dy);
}
#define LOOK current_mark
#define kSquare 1u
#define own_texture mark_sample
#include "particle_color.glsl"
#undef own_texture
#undef kSquare
#undef LOOK
#include "mark_shape.glsl"

void project_mark(uint number, vec4 world, vec3 dx, vec3 dy, vec3 normal, float exposure, inout Surface s, inout vec3 glow) {
    uint start = kRecord * number;
    vec4 x = mark_values(start), y = mark_values(start+4), z = mark_values(start+8);
    vec3 p = vec3(dot(world, x), dot(world, y), dot(world, z));
    if (any(greaterThan(abs(p), vec3(1)))) return;
    uvec4 images = mark_words(start + 28);
    uint bits = images.w;
    vec4 emission = mark_values(start + 20);
    if ((bits & 2u) != 0u && normal.y < emission.w) return;
    // A mark always projects the whole picture through XZ, independent of the sprite animation.
    vec2 uv = p.xz * 0.5 + 0.5;
    mark_dx = vec2(dot(dx, x.xyz), dot(dx, z.xyz)) * 0.5;
    mark_dy = vec2(dot(dy, x.xyz), dot(dy, z.xyz)) * 0.5;
    vec3 X = normalize(x.xyz), Y = normalize(y.xyz), Z = normalize(z.xyz);
    vec4 options = mark_values(start + 24);
    if ((bits & 16u) != 0u) {
        // Recover the face of the box on the camera ray. The number of layers depends on its distance.
        vec3 v = world.xyz - frame.eye.xyz;
        vec3 local = vec3(dot(v, x.xyz), dot(v, y.xyz), dot(v, z.xyz));
        vec3 entry = (1.0 + sign(local) * p) / max(abs(local), vec3(1e-10));
        v *= max(0.0, 1.0 - min(entry.x, min(entry.y, entry.z)));
        uv = mark_relief(images.z, uv, mark_dx, mark_dy, vec3(dot(v,X),dot(v,Y),dot(v,Z)), options.y, options.zw);
    }
    uvec4 inputs = mark_words(start + 32);
    uvec4 style = mark_words(start + 36);
    current_mark.picture[0] = MarkImage(images.x, style.z);
    current_mark.picture[1] = MarkImage(images.y, style.z >> 1);
    current_mark.color_input = inputs.xy;
    current_mark.alpha_input = inputs.zw;
    current_mark.color_from = style.x & 255u;
    current_mark.alpha_from = (style.x >> 8) & 255u;
    current_mark.color_mix = uvec3((style.x >> 16) & 255u, 0u, style.y & 255u);
    current_mark.alpha_mix = uvec3(style.x >> 24, 0u, (style.y >> 8) & 255u);
    vec4 texel = picture(0u, uv);
    texel = vec4(color_input(0u, texel), alpha_input(0u, texel));
    if ((style.z & 4u) != 0u) {
        vec4 other = picture(1u, uv);
        texel = joined(texel, vec4(color_input(1u, other), alpha_input(1u, other)), 0u);
    }
    vec4 a = mark_values(start+12), b = mark_values(start+16);
    float cover = alpha_of(joined(texel, vec4(1), 2u).a, a.a, b.a) * uintBitsToFloat(style.w);
    if (cover <= 0.0) return;
    if ((bits & 1u) != 0u) {
        vec2 bump = mark_sample(images.y, uv).rg;
        s.normal = mark_normal(normal, X, Y, Z, bump, options.x * cover, (bits & 8u) != 0u);
    }
    if ((bits & 4u) == 0u) {
        vec3 colour = color_of(texel.rgb, (style.z & 8u) != 0u ? b.rgb : a.rgb, b.rgb, vec3(1));
        // The game's mark turns its colour as every effect does and stores it with the surface's, 1 at most. Its light then turns both again.
        s.color = mix(s.color, to_working(clamp(turned(colour), 0.0, 1.0)), cover);
    }
    vec3 light = to_working(emission.rgb);
    light = (bits & 32u) != 0u ? shown_glow(light, exposure) : light * lighting.scale.x;
    glow = mix(glow, light, cover);
    s.glow *= 1.0 - cover;
}

vec3 ground_marks(uint material, vec3 world, MarkGradients gradients, float exposure, inout Surface s) {
    vec3 glow = vec3(0);
    if (!project_marks) return glow;
    // The solid picture rejects grass too. People are excluded by the caller.
    if (material != kNoMaterial && (materials[material].flags & 4u) != 0u) return glow;
    vec3 normal = s.normal;
    uvec2 q = uvec2(gl_FragCoord.xy) / 32u;
    if (any(greaterThanEqual(q, marks.grid.xy))) return glow;
    uint at = marks.grid.w * kRecord + (q.y * marks.grid.x + q.x) * marks.grid.z;
    uint groups = marks.data[at];
    while (groups != 0u) {
        uint group = uint(findLSB(groups));
        uint mask = marks.data[at + 1u + group];
        while (mask != 0u) {
            uint i = 32u * group + uint(findLSB(mask));
            project_mark(i, vec4(world, 1), gradients.dx, gradients.dy, normal, exposure, s, glow);
            mask &= mask - 1u;
        }
        groups &= groups - 1u;
    }
    return glow;
}
#else
vec3 ground_marks(uint material, vec3 world, MarkGradients gradients, float exposure, inout Surface s) { return vec3(0); }
#endif
