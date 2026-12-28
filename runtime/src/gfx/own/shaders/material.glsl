// Set 1: the game's textures and the materials that use them (own_textures.h). Every part that draws surfaces calls own_surface, so all of
// them look alike. A fragment shader that defines OWN_NO_TEXTURES reads no texture, for a GPU that cannot index a table of them.
// A vertex shader defines OWN_VERTEX too.
#define OWN_MATERIAL_FLAGS    // Material has `flags`
#define OWN_MATERIAL_HIDES_PEOPLE 512u   // its bit for Material::no_shapes
struct Material {         // GpuMaterial in own_textures.h, from own::Material (nxrt/own_materials.h)
    uint color[4];        // a layer's colour texture, 0: none
    uint normal[4];       // 0: flat
    uint surface[3];      // 0: rough and not metallic
    uint mask;
    vec2 uv_scale[4];
    float normal_scale[4];
    float added[3];
    float occlusion_power;
    float glow[3];
    float glow_albedo;
    uint blend;           // Blend in nxrt/own_materials.h
    uint id;
    uint cut_out;         // 1: by the first colour texture's alpha, 2: by its red
    uint back_turns;      // on back faces the normal 0: stays as it is, 1: turns round, 2: only the z of the mesh's does
    vec2 surface_scale;   // of the first layer's surface texture
    vec2 tiling;          // corners in one uv, of the net that hides the repeats of `tiled` layers
    uint detail_normal;
    float detail_normal_scale;
    uint glow_mask;       // 0: glows all over
    uint pattern;         // of the glow. 0: it stands still
    uint tiled;           // a bit for each layer
    uint sway;            // Sway in nxrt/own_materials.h
    uint flags;           // 1: corners do not get darker on it. 2 and 4: Casts in nxrt/own_materials.h. 8: the mask lies at the uv, else at the
                          // second uv. 16: the uv come from the place in the mesh's own space (extra[0]). 32: `pattern` is the noise of a thin film
                          // 64: Material::through_shaded. 128: Material::glow_as_shown. 256: Material::indoors_in_mesh.
                          // 512: OWN_MATERIAL_HIDES_PEOPLE. 2048: Material::deep. The upper half: Material::through, 1 is 65535
    uint ground_color;    // 0: the surface does not take the look of the ground
    uint ground_height, ground_normal;
    vec2 ground_rate;
    vec4 ground_place;    // size, middle
    float reflectance;    // of what is not metal: it mirrors 0.16 times the square of this straight on
    float indoors;        // which weight the light of a room has for it, 0 to 1
    float whole;          // below 1 the surface goes in a pattern of dots
    float fades_near;     // how much it does so close to the camera, 0 to 1
    vec4 extra[4];        // what only one kind of material has, listed in nxrt/own_materials.h
};
layout(std430, set = 1, binding = 1) readonly buffer Materials { Material materials[]; };

// How much is left of what gives way to the camera: all of it from range.x meters on, 1 - near of it at range.y. Towards the picture's sides (x: 0 to
// 1) both get shorter, up to a half: what stands there is less in the way. The numbers are those of the game's shaders.
float left_near(float whole, float near, vec2 range, float meters, float x) {
    if (near <= 0.0 || range.x <= range.y) return whole;
    x = x * 2.0 - 1.0;
    precise vec2 nearer = range * (1.0 - 0.5 * min(x * x, 1.0));
    range = nearer;
    // precise: the depth and the colour of a thing with holes come from two programs, which have to leave out the same points.
    precise float there = clamp((meters - range.y) / (range.x - range.y), 0.0, 1.0), left = whole * (1.0 + (there * there - 1.0) * near);
    return left;
}
const uint kNoMaterial = 0xffffffffu;
#ifndef OWN_LOOKS
const bool kOneLayer = false, kCommon = false;   // as in world_surface.glsl
#endif
const uint kBlendNone = 0u, kBlendVertex = 1u, kBlendMask = 2u, kBlendDetail = 3u, kBlendPair = 4u, kBlendSlope = 5u, kBlendTerrain = 6u, kBlendTint = 7u;
const float kMinRoughness = 0.045;

struct Surface {
    vec3 color;           // linear. Occlusion is in it: the materials have it only in the mask of kBlendDetail and its likes
    float alpha;          // of the first layer's colour texture, or its red (Material::cut_out): below one half there is nothing in a cut-out material
    vec3 normal;          // unit length, in the world. On the side that is seen, except where the material says otherwise
    vec3 smooth_normal;   // the same without bumps
    float roughness;      // kMinRoughness to 1, perceptual (its square is the width of a highlight)
    float metal;          // 0 to 1
    vec3 glow;            // light that the surface gives off, linear, to be added after the lighting
    float reflectance;    // what it mirrors although it is no metal: 0.16 times its square, looked at straight on
    float indoors;        // which light from all around it takes: 0 that of outdoors, 1 that of rooms, 0.5 both
    float through;        // how much of the sun comes through it, 0: it is not thin
    bool through_shaded;  // a shadow takes some of that
    bool leaf;            // it mirrors nothing where its normal points away from the camera
};

// One quiet tint per material where there is no colour texture: neighbours stay apart and none stands out.
vec3 plain_color(uint id) {
    uint h = id * 2654435761u;
    return vec3(0.50) + 0.14 * (vec3(float(h >> 24), float((h >> 16) & 255u), float((h >> 8) & 255u)) / 255.0 - 0.5);
}
// What a mesh says of its own parts, in its second uv attribute: whether they are indoors, and how thin they are. With and without textures.
float indoors_of(uint index, vec4 uv2) { return (materials[index].flags & 256u) != 0u ? uv2.x : materials[index].indoors; }
float through_of(uint index, vec4 uv2) { return clamp(uv2.y, 0.0, 1.0) * float(materials[index].flags >> 16) / 65535.0; }
bool leaf_of(uint index) { return (materials[index].flags & 6u) == 2u; }   // Casts::Leaves

Surface plain_surface(uint index, uint id, vec4 uv2, vec3 normal) {
    Surface s = Surface(plain_color(id), 1.0, normal, normal, 1.0, 0.0, vec3(0.0), 0.0, 0.5, 0.0, false, false);
    if (index != kNoMaterial) {
        s.color = plain_color(materials[index].id);
        s.reflectance = materials[index].reflectance;
        s.indoors = indoors_of(index, uv2);
        s.through = through_of(index, uv2);
        s.through_shaded = (materials[index].flags & 64u) != 0u;
        s.leaf = leaf_of(index);
    }
    return s;
}

#ifndef OWN_NO_TEXTURES
#extension GL_EXT_nonuniform_qualifier : require
layout(set = 1, binding = 0) uniform sampler2D textures[];
#ifndef OWN_MIP_BIAS
#define OWN_MIP_BIAS 0.0
#endif
#ifndef OWN_TIME          // the game's clock for what moves by itself, seconds
#define OWN_TIME 0.0
#endif
#ifdef OWN_SHARPEST        // whatever the picture is drawn into
vec4 own_texture(uint number, vec2 uv) { return textureLod(textures[nonuniformEXT(number)], uv, 0.0); }
#else
vec4 own_texture(uint number, vec2 uv) { return texture(textures[nonuniformEXT(number)], uv, OWN_MIP_BIAS); }
#endif

// The same picture again and again shows on wide ground. A tiled layer is cut into triangles by a net, and each corner of the net moves the
// picture by an amount of its own: a pixel sees the three pictures of its corners, mostly the nearest.
// By how much: the "FAST32" hash of Brian Sharpe (GPU-Noise-Lib), which the game uses too, so that a stain lies where it does there. The second
// number is the hash of the next corner. The large products leave few bits of fraction: another order of the steps gives other places.
vec2 corner_shift(vec2 corner) {
    const float kStep = 1.0 / 71.0;
    precise vec2 place = corner * kStep;
    precise vec3 at = vec3(place, place.x + kStep);
    at -= floor(at);
    at = fma(at, vec3(71.0), vec3(26.0, 161.0, 26.0));
    at *= at;
    precise float row = at.y * (1.0 / 951.135664);
    precise vec2 sum = at.xz * row;
    return sum - floor(sum);
}
// Where a pixel lies in the net: the same for all textures of a material, so it is worked out once, before the first of them is read.
struct Net { vec2 at; vec3 near; vec2 shift[3]; };   // near: the share of each corner's picture
Net net = Net(vec2(0.0), vec3(0.0), vec2[3](vec2(0.0), vec2(0.0), vec2(0.0)));
void find_net(uint index, vec2 uv) {
    if (kCommon || materials[index].tiled == 0u) return;
    vec2 at = uv * materials[index].tiling, corner = floor(at * 2.0), f = at * 2.0 - corner;
    bool far = f.x + f.y >= 1.0;
    vec3 near = pow(abs(far ? vec3(f.x + f.y - 1.0, 1.0 - f.x, 1.0 - f.y) : vec3(1.0 - f.x - f.y, f.y, f.x)), vec3(16.0));
    // Two of three corners seldom show: what has less than a thousandth is not read. The rest gives up as much, so that nothing jumps.
    near = max(near / (near.x + near.y + near.z) - 0.001, 0.0);
    near /= near.x + near.y + near.z;
    net = Net(at, near, vec2[3](corner_shift(corner + (far ? 1.0 : 0.0)), corner_shift(corner + vec2(0.0, 1.0)), corner_shift(corner + vec2(1.0, 0.0))));
}
vec4 tiled_texture(uint number, vec2 uv, vec2 scale, vec2 tiling) {
    vec2 dx = dFdx(uv * scale) * exp2(OWN_MIP_BIAS), dy = dFdy(uv * scale) * exp2(OWN_MIP_BIAS), back = scale / tiling;
    vec4 sum = vec4(0.0);
    for (int i = 0; i < 3; ++i) if (net.near[i] > 0.0) sum += textureGrad(textures[nonuniformEXT(number)], (net.at + net.shift[i]) * back, dx, dy) * net.near[i];
    return sum;
}
vec2 first_moved = vec2(0.0);                   // how far the first layer lies beside its place, in its own uv: deep_place
// One of a layer's textures. find_net comes first.
vec4 layer_texture(uint index, int layer, uint number, vec2 uv) {
    vec2 scale = materials[index].uv_scale[layer];
    if (!kCommon && (materials[index].tiled >> layer & 1u) != 0u) return tiled_texture(number, uv, scale, materials[index].tiling);
    precise vec2 at = uv * scale;               // as in left_near
    if (!kCommon && layer == 0) at += first_moved;
    return own_texture(number, at);
}

// How many layers there are, and the share of each. mask: the texel of the mask texture, or the mesh's shares for kBlendVertex.
int layer_count(uint blend) {
    return blend == kBlendNone || blend == kBlendTint ? 1 : blend == kBlendPair ? 2 : blend == kBlendTerrain ? 4 : 3;
}
vec4 layer_shares(uint blend, vec4 mask) {
    if (blend == kBlendVertex) {
        float sum = mask.x + mask.y + mask.z;
        return vec4(max(1.0 - sum, 0.0), mask.xy / max(sum, 1.0), 0.0);
    }
    if (blend == kBlendMask) return vec4(mask.xyz, 0.0);
    if (blend == kBlendTerrain) return vec4(mask.xyz, clamp(1.0 - mask.x - mask.y - mask.z, 0.0, 1.0));
    if (blend == kBlendPair) return vec4(1.0 - mask.z, mask.z, 0.0, 0.0);
    return vec4((1.0 - mask.z) * (1.0 - mask.w), mask.z * (1.0 - mask.w), mask.w, 0.0);
}
// Which layers have to be read: those with a share here or in the pixels that are looked at together with this one, which take the mip level from
// each other. A step to the side and one up or down reach all four.
bvec4 layers_read(vec4 shares) {
    vec4 some = vec4(notEqual(shares, vec4(0.0)));
#ifndef OWN_VERTEX
    some += abs(dFdxFine(some));
    some += abs(dFdyFine(some));
#endif
    return greaterThan(some, vec4(0.0));
}
bool has_detail(uint blend) { return blend >= kBlendDetail && blend <= kBlendSlope; }

// A normal in tangent space, from a texel. Only x and y are scaled, as the game does.
vec3 bump(vec2 texel, float scale) {
    vec2 xy = texel * 2.0 - 1.0;
    return vec3(xy * scale, sqrt(clamp(1.0 - dot(xy, xy), 0.0, 1.0)));
}
vec3 layer_bump(uint index, int layer, vec2 uv) {
    uint number = materials[index].normal[layer];
    return number == 0u ? vec3(0.0, 0.0, 1.0) : bump(layer_texture(index, layer, number, uv).xy, materials[index].normal_scale[layer]);
}
vec3 detail_bump(uint index, vec2 uv2) {
    uint number = materials[index].detail_normal;
    return number == 0u ? vec3(0.0, 0.0, 1.0) : bump(own_texture(number, uv2).xy, materials[index].detail_normal_scale);
}
// From tangent space to the world. n: unit length. up: what stands for n on this side of the surface. A mesh without tangents stays smooth.
// bent_way: not up to length, which a bump with a strength other than 1 is not.
vec3 bent_way(vec3 n, vec3 up, vec4 tangent, vec3 b) {
    if (dot(tangent.xyz, tangent.xyz) <= 1e-12) return up;
    vec3 t = normalize(tangent.xyz);
    return up * b.z + t * b.x + cross(n, t) * (tangent.w * b.y);
}
vec3 bent_normal(vec3 n, vec3 up, vec4 tangent, vec3 b) {
    vec3 bent = bent_way(n, up, tangent, b);
    return dot(bent, bent) > 1e-12 ? normalize(bent) : up;
}
vec3 bent_normal(vec3 n, vec4 tangent, vec3 b) { return bent_normal(n, n, tangent, b); }

#ifndef OWN_VERTEX
// Material::deep: how far beside its place the first layer is seen, in its own uv, when it is looked at from to_eye. The way of the eye goes down into it,
// and ends where the height is above it. The game walks in 16 to 24 steps, ours takes four that are as long as this height allows, and a straight line in
// between: with joints that are 3 % of a repeat wide it is off by a tenth of the way. The third axis runs against the uv in the game's
// meshes, so only the first has a minus. n: unit length.
vec2 deep_place(uint index, vec2 uv, vec3 to_eye, vec3 n, vec4 tangent) {
    vec4 deep = materials[index].extra[0];
    vec3 t = tangent.xyz - n * dot(n, tangent.xyz), eye = normalize(to_eye);
    float straight = max(dot(n, eye), 1e-3), size = dot(t, t);   // 1e-3: a guess, against a division by 0
    if (size <= 1e-12) return vec2(0.0);
    t *= inversesqrt(size);
    vec2 way = vec2(-dot(t, eye), dot(cross(n, t), eye) * tangent.w) * (deep.x / straight), at = uv * materials[index].uv_scale[0];
    uint number = materials[index].surface[0];
    float level = textureQueryLod(textures[nonuniformEXT(number)], at).y + OWN_MIP_BIAS;
    float lowest = 1.0 - 1.0 / max(trunc(mix(deep.z, deep.w, 1.0 - straight)), 1.0) - deep.y;   // the way ends there at the latest: no height is below 0
    float before = textureLod(textures[nonuniformEXT(number)], at, level).z - lowest, gone = 0.0;
    if (before >= 0.0) return vec2(0.0);
    for (int i = 1; i <= 4; ++i) {
        float next = lowest * 0.25 * float(i), over = textureLod(textures[nonuniformEXT(number)], at + way * next, level).z + next - lowest;
        if (over >= 0.0) return way * mix(gone, next, before / (before - over));
        before = over;
        gone = next;
    }
    return way * lowest;
}
#endif
float cover_of(uint index, vec4 texel) { return materials[index].cut_out == 2u ? texel.r : texel.a; }
// Colour and alpha, and what the rest needs of it. up: kBlendSlope's least share of the second layer.
Surface surface_color(uint index, vec2 uv, vec4 uv2, float up, out vec4 mask, out vec4 shares, out bvec4 read) {
    uint blend = materials[index].blend;
    find_net(index, uv);
    vec4 first = layer_texture(index, 0, materials[index].color[0], uv);
    Surface s = Surface(first.rgb, cover_of(index, first), vec3(0.0), vec3(0.0), 1.0, 0.0, vec3(0.0), materials[index].reflectance,
                        indoors_of(index, uv2), through_of(index, uv2), (materials[index].flags & 64u) != 0u, leaf_of(index));
    mask = vec4(0.0);
    shares = vec4(1.0, 0.0, 0.0, 0.0);
    read = bvec4(true, false, false, false);
    if (kOneLayer || blend == kBlendNone) return s;
    mask = blend == kBlendVertex ? uv2 : materials[index].mask == 0u ? vec4(1.0) : own_texture(materials[index].mask, (materials[index].flags & 8u) != 0u ? uv : uv2.xy);
    vec3 added = vec3(materials[index].added[0], materials[index].added[1], materials[index].added[2]);
    if (blend == kBlendTint) {
        s.color *= mix(vec3(1.0), added, mask.x);
        return s;
    }
    if (blend == kBlendSlope) mask.z = max(mask.z, up);
    shares = layer_shares(blend, mask);
    read = layers_read(shares);
    vec4 sum = first * shares.x;
    for (int i = 1; i < layer_count(blend); ++i) if (read[i]) sum += layer_texture(index, i, materials[index].color[i], uv) * shares[i];
    s.color = sum.rgb;
    if (has_detail(blend)) s.color = (s.color + mask.x * added) * pow(mask.y, materials[index].occlusion_power);
    if (blend == kBlendTerrain) s.roughness = clamp(sum.a, kMinRoughness, 1.0);   // the colour textures' alpha
    return s;
}
bool has_textures(uint index) { return index != kNoMaterial && materials[index].color[0] != 0u; }
#endif

// index: in the material list. id: for the tint when index is kNoMaterial. uv2: the mesh's second uv attribute, which is the layers' shares
// for kBlendVertex. All texture coordinates come from one triangle's attributes, so the mip level is right although the numbers differ.
// This one gives colour and alpha only, the rest is that of a plain surface without a normal.
Surface own_surface(uint index, uint id, vec2 uv, vec4 uv2) {
#ifndef OWN_NO_TEXTURES
    if (has_textures(index)) {
        vec4 mask, shares;
        bvec4 read;
        return surface_color(index, uv, uv2, 0.0, mask, shares, read);
    }
#endif
    return plain_surface(index, id, uv2, vec3(0.0));
}

#ifndef OWN_VERTEX
// All of it. normal: the mesh's, up to length but not zero. tangent: the mesh's in the world, w the side of the third axis; zero: the mesh has
// none and stays smooth. The pipeline has to know which faces are front ones (PipelineDesc::front): the other side's normal is turned around, unless
// the material says that it stays.
Surface own_surface(uint index, uint id, vec2 uv, vec4 uv2, vec3 normal, vec4 tangent) {
    vec3 n = normalize(normal);
    uint turns = gl_FrontFacing ? 0u : index == kNoMaterial ? 1u : materials[index].back_turns;
    float side = turns == 1u ? -1.0 : 1.0;
    vec3 up_here = turns == 2u ? vec3(n.xy, -n.z) : n;
#ifndef OWN_NO_TEXTURES
    if (has_textures(index)) {
        uint blend = kOneLayer ? kBlendNone : materials[index].blend;
        vec3 detail = has_detail(blend) ? detail_bump(index, uv2.xy) : vec3(0.0, 0.0, 1.0);
        float up = 0.0;
        if (blend == kBlendSlope)
            up = clamp((dot(bent_way(n, n, tangent, detail) * side, materials[index].extra[0].xyz) + materials[index].extra[0].w) * 8.0 - 8.0, 0.0, 1.0);
        vec4 mask, shares;
        bvec4 read;
        Surface s = surface_color(index, uv, uv2, up, mask, shares, read);
        vec3 b = vec3(0.0);
        for (int i = 0; i < layer_count(blend); ++i) if (read[i]) b += layer_bump(index, i, uv) * shares[i];
        b = vec3(b.xy + detail.xy, b.z * detail.z);
        if (blend != kBlendTerrain) {
            uint first = materials[index].surface[0];
            vec2 ms = vec2(0.0);
            if (blend == kBlendPair) {              // one texture with both layers' values
                if (first != 0u) ms = mix(layer_texture(index, 0, first, uv).xy, layer_texture(index, 1, first, uv).zw, shares.y);
            } else if (blend == kBlendVertex || blend == kBlendMask) {
                for (int i = 0; i < 3; ++i) {
                    uint number = materials[index].surface[i];
                    if (number != 0u && read[i]) ms += layer_texture(index, i, number, uv).xy * shares[i];
                }
            } else if (first != 0u) {
                ms = !kCommon && (materials[index].tiled & 1u) != 0u ? layer_texture(index, 0, first, uv).xy : own_texture(first, uv * materials[index].surface_scale).xy;
            }
            s.metal = ms.x;
            s.roughness = clamp(1.0 - ms.y, kMinRoughness, 1.0);
        }
        s.smooth_normal = up_here * side;
        s.normal = bent_normal(n, up_here, tangent, b) * side;
        if (kOneLayer) return s;
        vec3 glow = vec3(materials[index].glow[0], materials[index].glow[1], materials[index].glow[2]);
        uint glow_mask = materials[index].glow_mask;
        float amount = glow_mask == 0u ? 1.0 : own_texture(glow_mask, blend == kBlendMask || blend == kBlendTint || has_detail(blend) ? uv2.xy : (materials[index].flags & 1024u) != 0u ? uv * materials[index].uv_scale[0] : uv).x;
        uint pattern = materials[index].pattern;
        if (!kCommon && pattern != 0u && (materials[index].flags & 32u) == 0u) {
            // Two copies of the pattern climb the surface. Each jumps back to its start while only the other is seen.
            float phase = fract(OWN_TIME * materials[index].extra[1].z);
            vec3 t = dot(tangent.xyz, tangent.xyz) > 1e-12 ? normalize(tangent.xyz) : vec3(0.0);
            vec2 climb = vec2(t.y, cross(normalize(normal), t).y * tangent.w), at = uv * materials[index].extra[1].xy;
            float a = own_texture(pattern, at - climb * phase).x, b = own_texture(pattern, at - climb * fract(phase + 0.5)).x;
            amount *= mix(a, b, 0.5 + 0.5 * cos(phase * 6.28318531)) * materials[index].extra[0].w;
            glow = mix(materials[index].extra[0].xyz, glow, amount);
        } else glow *= amount;
        s.glow = glow * mix(vec3(1.0), s.color, materials[index].glow_albedo);
        return s;
    }
#endif
    return plain_surface(index, id, uv2, up_here * side);
}
#endif
