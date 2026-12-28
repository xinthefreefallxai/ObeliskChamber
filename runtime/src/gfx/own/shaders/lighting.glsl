#ifdef OWN_SPOT
#define LIGHT_SET 1
#else
#define LIGHT_SET 2
#endif
// Set 2, matching LightingUniforms in own_lighting.cpp. The maps have positive viewport height.
struct SunMap {
    vec4 clip[3];
    vec4 bias;   // normal offset in world units, depth offset in clip units
    vec4 slope[3];   // times a surface's normal: how the depth rises from one map point to the next, right and up, both over the third, which is its
                     // cosine to the light. w of that: depth of one unit along the light
};
struct SelfMap { vec4 clip[3]; vec4 tile; vec4 filter_data; };
struct Room {                 // Surroundings::Box
    vec4 center, half_size;   // w: its light's weight outdoors and indoors
    vec4 fade_below, fade_above;
    vec4 walls[2];            // two opposite corners. The first w: 1 when there are any
};
layout(std140, set = LIGHT_SET, binding = 0) uniform Lighting {
    vec4 sun_direction;   // towards the sun, local light mask words
    vec4 sun_color;
    vec4 sky_color;       // upper ambient, near shade strength
    vec4 ground_color;    // lower ambient, distant shade strength
    vec4 scale;           // exposure, shadow strength, filter offset in UV, shade exponent
    vec4 tint;            // near shadow colour, cosine range
    vec4 distant;         // distant shadow colour, start distance
    vec4 eye;             // camera position, inverse distance range
    vec4 rotation;        // wind direction and mask rotation
    vec4 period;          // tile size, displacement and inverse mask width
    vec4 fade;            // amount, start distance, inverse distance range and exponent
    SunMap maps[5];
    vec4 sphere[4];       // receiver balls before the last square
    vec4 splits;          // count, inverse fade distance, then for people: phase of the turning spots, 1 with smoothing over time
    vec4 people_bias;     // xy: people in maps 3 and 4, zw: last map drift from the requested centre
    vec4 mirror;          // share of the sun's light in what smooth surfaces mirror of it, visible capsules, 1: the whole place has a mirrored cube, how many rooms
    Room rooms[8];
    vec4 through;         // the sun through thin things (own::Light): turned away, always, what a shadow leaves of it, bend
    vec4 through_power;   // x. y: own::kGlowShown, z: own::light_scale
    uvec4 mirror_table[64];   // own_mirror.h
    vec4 fallback[2];     // upper and lower estimate when no probe. First w selects the loaded dome cube
    // Land in a light of its own (land_light.glsl). Nothing but the first w is read where there is none.
    vec4 land_way;        // towards that light, the number of its picture in the table of textures, 0: none
    vec4 land_place;      // scale and shift of the picture
    vec4 land_strength;   // of its four channels
    vec4 land_key;        // colour, one over the width of its shade
    vec4 land_around;
    vec4 land_tint;       // of its shade, with its strength. w: effects have one
    SelfMap personal[16]; // origin and edge in texels, fade toward full light
    vec4 level[5];        // of each map: how much deeper a level plane gets with each point, least value and step of sun_bounds
} lighting;
layout(set = LIGHT_SET, binding = 1) uniform sampler2D near_sun;         // the depths themselves: sun_share blends them before it compares
layout(set = LIGHT_SET, binding = 2) uniform sampler2D far_sun;
layout(set = LIGHT_SET, binding = 11) uniform sampler2DArray distant_sun;
layout(set = LIGHT_SET, binding = 14) uniform usampler2DArray sun_bounds;    // sun_bounds.comp. Layers 5 and 6: the near maps as people see them

layout(set = LIGHT_SET, binding = 3) uniform samplerCube irradiance;
layout(set = LIGHT_SET, binding = 10) uniform samplerCube dome_weights;

// The two weights need not add to one. The separate sky estimate is used only
// when the probe is missing and must not take the place's dome weights.
vec3 own_dome(vec3 way) {
    float t = clamp(way.y * 0.5 + 0.5, 0.0, 1.0);
    vec2 weights = vec2(t, 1.0 - t);
    if (lighting.fallback[0].w > 0.0)
        weights = textureLod(dome_weights, vec3(way.xy, -way.z), 0.0).rg;
    return lighting.sky_color.rgb * weights.r + lighting.ground_color.rgb * weights.g +
           mix(lighting.fallback[1].rgb, lighting.fallback[0].rgb, t);
}

// Our five samples for people. Python recipe: rng = random.Random(173254). For r in (6, 14, 15, 16, 20) / 16,
// take a = radians(rng.randrange(360)), then round r * (cos(a), sin(a)) to five decimals. The seed keeps the
// samples apart and their mean about a third of a radius unit above centre. The outer one reaches 1.25.
// Subtract the actual mean when the disk stands still. With rotation it averages out over the turns.
const vec2 shadow_disk[5] = vec2[](vec2(0.06512, -0.36930), vec2(0.85588, 0.18192), vec2(-0.35119, 0.86923),
                                   vec2(-0.99027, -0.13917), vec2(0.56749, 1.11376));
const vec2 shadow_mean = (shadow_disk[0] + shadow_disk[1] + shadow_disk[2] + shadow_disk[3] + shadow_disk[4]) / 5.0;

// Jorge Jimenez, interleaved gradient noise (SIGGRAPH 2014). Both shadow passes turn the disk by this angle.
float shadow_angle(vec2 pixel) {
    return 6.2831853 * fract(52.982918 * fract(dot(pixel, vec2(0.06711056, 0.00583715))));
}

#ifndef OWN_SPOT
#ifndef OWN_SUN_ONLY                                   // that is all a vertex shader takes from here: the shadow maps and the clouds
layout(set = 2, binding = 12) uniform sampler2D self_sun;      // the depths themselves

float own_self_visibility(vec3 world, uint person) {
    if (person == 0u || person > 16u) return 1.0;
    SelfMap m = lighting.personal[person - 1u];
    if (m.tile.z <= 0.0) return 1.0;
    vec4 p = vec4(world, 1.0);
    vec3 clip = vec3(dot(p, m.clip[0]), dot(p, m.clip[1]), dot(p, m.clip[2]));
    if (max(abs(clip.x), abs(clip.y)) > 1.0) return 1.0;
    vec2 center = m.tile.xy + (clip.xy * 0.5 + 0.5) * m.tile.z;
    // The same five rotated positions as the sun pass, and like there each is a blend of four depths that is compared once. Four depths
    // compared one by one are steps, and on skin and cloth that the light only grazes those steps show as dots.
    // The game flips V after projection. Our positive-height viewport does not.
    vec2 pixel = gl_FragCoord.xy + m.filter_data.y;
    float angle = shadow_angle(pixel);
    vec2 a = vec2(cos(angle), sin(angle));
    mat2 turn = mat2(a, vec2(-a.y, a.x));
    vec2 step_uv = 1.0 / vec2(textureSize(self_sun, 0));
    float value = 0.0, depth = clamp(clip.z + m.filter_data.x, 0.0, 1.0);
    for (int j = 0; j < 5; ++j) {
        vec2 p = center + vec2(1.0, -1.0) * m.filter_data.z * (turn * shadow_disk[j]);
        vec2 uv = clamp(p, m.tile.xy + 0.5, m.tile.xy + m.tile.z - 0.5);
        vec2 q = uv - 0.5, f = fract(q);
        vec4 four = textureGather(self_sun, (floor(q) + 1.0) * step_uv);
        float tap = mix(mix(four.w, four.z, f.x), mix(four.x, four.y, f.x), f.y) <= depth ? 1.0 : 0.0;
        value += all(lessThan(abs(uv - p), vec2(0.5))) ? tap : 1.0;
    }
    return mix(value * 0.2, 1.0, m.tile.w);
}
#endif

layout(set = 2, binding = 4) uniform sampler2D cloud_a;
layout(set = 2, binding = 5) uniform sampler2D cloud_b;

vec2 cloud_uv(vec2 p) {
    vec2 t = clamp(mod(p, lighting.period.xy) * lighting.period.w, 0.0, 1.0) - 0.5;
    vec2 r = lighting.rotation.zw;
    return 0.5 + r.x * t.yx + r.y * vec2(t.x, -t.y);
}

float cloud_light(vec3 world) {
    vec2 wind = lighting.rotation.xy;
    vec2 p = vec2(dot(world.zx, wind * vec2(1.0, -1.0)), dot(world.xz, wind) - lighting.period.z);
    float a = textureLod(cloud_a, cloud_uv(p), 0.0).r;
    float b = textureLod(cloud_b, cloud_uv(p + 0.5 * lighting.period.xy), 0.0).r;
    float t = (distance(world, lighting.eye.xyz) - lighting.fade.y) * lighting.fade.z;
    float amount = lighting.fade.x * (1.0 - pow(clamp(t, 0.0, 1.0), lighting.fade.w));
    return mix(1.0, a * b, amount);
}

#endif

vec3 sun_coord(SunMap m, vec3 world, vec3 normal) {
    vec4 p = vec4(world + normal * m.bias.x, 1.0);
    return vec3(dot(m.clip[0], p), dot(m.clip[1], p), dot(m.clip[2], p) + m.bias.y);
}

// Fade near the edge of each square. The receiver can use the finer map anywhere inside it.
float sun_weight(vec3 p) {
    if (p.z <= 0.0 || p.z >= 1.0) return 0.0;
    return 1.0 - smoothstep(0.86, 0.99, max(abs(p.x), abs(p.y)));
}

// Four bilinear comparisons cover both sides of a texel boundary without a wide blur.
float soft_sun(sampler2D map, vec2 uv, float depth) {
    float edge = float(textureSize(map, 0).x);
    vec2 spot = uv * edge - 0.5, f = fract(spot);
    vec4 lit = vec4(lessThanEqual(textureGather(map, (floor(spot) + 1.0) / edge), vec4(depth)));
    return mix(mix(lit.w, lit.z, f.x), mix(lit.x, lit.y, f.x), f.y);
}
float filtered_sun(sampler2D map, vec3 p) {
    vec2 uv = p.xy * 0.5 + 0.5, offset = lighting.scale.zz;
    return 0.25 * (soft_sun(map, uv + offset, p.z) + soft_sun(map, uv - offset, p.z) +
                   soft_sun(map, uv + vec2(offset.x, -offset.y), p.z) + soft_sun(map, uv + vec2(-offset.x, offset.y), p.z));
}

// The depths of the four map points round a corner between them. A layer number may vary across the picture. The descriptors never do.
vec4 sun_four(int i, vec2 uv, float layer) {
    if (i == 0) return textureGather(near_sun, uv);
    if (i == 1) return textureGather(far_sun, uv);
    return textureGather(distant_sun, vec3(uv, layer));
}

// Most places are wholly lit or wholly in the shade. One read of the bounds around them proves that for all the blends of four depths up to
// `far` points from a corner, 3 at most: 1 or 0, or -1 where they have to be read. width: of the depths over which one goes over from lit to
// shaded, half of it to each side. given: how much of the room for all of them the answer lit does without.
float sun_at_once(int i, vec2 corner, float depth, float far, float width, float given) {
    vec4 level = lighting.level[i];
    if (level.w <= 0.0) return -1.0;
    ivec3 blocks = textureSize(sun_bounds, 0);
    // The two by two blocks round the nearest corner between blocks hold all those points, whose middles are up to 3.5 from here.
    uvec4 both = textureGather(sun_bounds, vec3(floor(corner / 8.0 + 0.5) / vec2(blocks.xy), float(i < 2 && blocks.z > 5 ? i + 5 : i)));
    uvec4 low = both & 0xffffu, high = both >> 16;
    // The bounds count from the plane and the comparisons do not: allow for its slope as far as the last blend.
    float here = depth - dot(corner - 0.5 * float(textureSize(near_sun, 0).x), level.xy) - level.z, room = far * (abs(level.x) + abs(level.y)) + 0.5 * width;
    if (level.w * float(max(max(high.x, high.y), max(high.z, high.w))) <= here - room + given) return 1.0;
    if (level.w * float(min(min(low.x, low.y), min(low.z, low.w))) > here + room) return 0.0;
    return -1.0;
}

// The share of the sun that reaches a place, over a square of four map points. The game asks 25 points of a disc for it, each a blend of
// four depths that is compared once: whatever covers one of the four darkens the point, which closes gaps between leaves. It turns the disc from pixel
// to pixel, and the picture shows that as grain. Here every corner between map points within reach is asked once, by the same
// blend, and counts by how much of the square lies round it. So there is no grain, and nothing changes when the camera moves.
// A rail or a twig may cover a single row of map points. A corner between points sees no more than half of it, and it would have no shade until it is twice as
// far off as the allowance. So each point also counts by itself, in a square one point narrower. The more shade of the two holds. On any plane, however steep,
// that is the corners': the single points add none there.
// The game's points move along with the pixel, and the corners do not. Below something nearly parallel, such as the other side of a cloth, the corners would
// change one after the other, a stripe for each map point. So a corner goes over from lit to shaded while the depth changes by `width`: as much as the
// surface's own depth does from one map point to the next.
#ifdef OWN_FEW_SUN_READS
const int kSunFours = 2;    // smoke can overlap many times: a square of two points
#else
const int kSunFours = 3;
#endif
float sun_share(int i, vec3 p, float layer, float width) {
    float edge = float(textureSize(near_sun, 0).x);   // all maps have the same
    vec2 spot = p.xy * edge, corner = floor(spot + 0.5), t = spot - corner;
    const float reach = float(kSunFours - 1);
    // Lit is counted from the place and not from its corner, half a point off at most, or open ground under a low sun would have its one read only in part.
    // The first and the last corner of a row count less the farther they are, and the outermost one of all has next to no weight: even where all depths are
    // as near as they may be, that gives away no more than a sixtieth of the sun.
    vec2 plane = lighting.level[i].xy, rise = abs(plane);
    float less = min(rise.x, rise.y), outermost = kSunFours == 3 ? less * (2.0 - less / max(max(rise.x, rise.y), 1e-20)) : 0.0;
    float given = outermost - 0.5 * max(rise.x + rise.y - width, 0.0) - dot(t, plane);
    float all = sun_at_once(i, corner, p.z, reach, width, given);
    if (all >= 0.0) return all;
    // Of the corners in a row the first and the last count in part. The even ones lie inside a read, the odd ones between two.
    vec3 even = kSunFours == 3 ? vec3(0.5 - t.x, 1.0, 0.5 + t.x) : vec3(0.5 - t.x, 0.5 + t.x, 0.0);
    vec2 odd = vec2(1.0, reach - 1.0);
    vec3 inside_before = vec3(0.0);
    vec2 between_before = vec2(0.0);
    vec4 single = kSunFours == 3 ? vec4(0.5 - t.x, 1.0, 1.0, 0.5 + t.x) : vec4(0.5 - t.x, 0.0, 0.5 + t.x, 0.0);   // in the order in which they are asked
    float sum = 0.0, covered = 0.0, limit = 4.0 * p.z, steep = 0.25 / width;   // the blends are sums of four
    for (int row = 0; row < kSunFours; ++row) {
        vec4 four[3];
        for (int k = 0; k < 3; ++k)
            four[k] = k < kSunFours ? sun_four(i, (corner - reach + 2.0 * vec2(k, row)) / edge, layer) : vec4(0.0);
        for (int half_row = 0; half_row < 2; ++half_row) {
            vec3 left = half_row == 0 ? vec3(four[0].w, four[1].w, four[2].w) : vec3(four[0].x, four[1].x, four[2].x);
            vec3 right = half_row == 0 ? vec3(four[0].z, four[1].z, four[2].z) : vec3(four[0].y, four[1].y, four[2].y);
            vec3 inside = left + right;
            vec2 between = right.xy + left.yz;
            int n = 2 * row + half_row;
            if (n > 0) {
                float share = n == 1 ? 0.5 - t.y : n == 2 * kSunFours - 1 ? 0.5 + t.y : 1.0;
                sum += share * (dot(even, clamp((limit - inside_before - inside) * steep + 0.5, 0.0, 1.0)) +
                                dot(odd, clamp((limit - between_before - between) * steep + 0.5, 0.0, 1.0)));
            }
            if (n > 0 && n < 2 * kSunFours - 1) {
                float share = n == 1 ? 0.5 - t.y : n == 2 * kSunFours - 2 ? 0.5 + t.y : 1.0;
                covered += share * dot(single, vec4(greaterThan(vec4(right.xy, left.yz), vec4(p.z))));
            }
            inside_before = inside;
            between_before = between;
        }
    }
    const float whole = 4.0 * reach * reach;
    return min(sum, whole - covered) / whole;
}

// As in the game, people have five spots of the sun, up to two and a half map points away. Each is a blend of four depths, compared once.
// None is in the middle, so all of them turn from pixel to pixel, where smoothing over time gathers the turns. Without it they stand still,
// moved so that their mean is in the middle: else every shadow would lie two thirds of a point to one side.
float sun_spots(int i, vec3 p, float layer) {
    float edge = float(textureSize(near_sun, 0).x);
    vec2 middle = p.xy * edge;
    float all = sun_at_once(i, floor(middle + 0.5), p.z, 3.0, 0.0, 0.0);
    if (all >= 0.0) return all;
    vec2 turn = vec2(1.0, 0.0), mean = shadow_mean;
#if !defined OWN_SPOT && !defined OWN_SUN_ONLY
    if (lighting.splits.w > 0.0) {
        vec2 pos = floor(gl_FragCoord.xy) + lighting.splits.z;
        float angle = shadow_angle(pos);
        turn = vec2(cos(angle), sin(angle));
        mean = vec2(0.0);
    }
#endif
    float seen = 0.0;
    for (int j = 0; j < 5; ++j) {
        // Our depth pictures grow down the image.
        vec2 s = shadow_disk[j] - mean;
        vec2 q = middle + 2.0 * vec2(turn.x * s.x - turn.y * s.y, -turn.y * s.x - turn.x * s.y) - 0.5, f = fract(q);
        vec4 four = sun_four(i, (floor(q) + 1.0) / edge, layer);
        seen += mix(mix(four.w, four.z, f.x), mix(four.x, four.y, f.x), f.y) <= p.z ? 1.0 : 0.0;
    }
    return 0.2 * seen;
}

// surface: across the triangle itself, of any length and on either side. The maps hold the triangles, and the normal can have bumps or, on a leaf, be
// another one altogether. Of no length where it is not known: then every corner goes over at once.
float sun_disc(int i, vec3 world, vec3 normal, vec3 surface, bool people) {
    SunMap m = lighting.maps[i];
    if (m.bias.w <= 0.0) return 1.0;
    if (people && i >= 2) m.bias.y = lighting.people_bias[i - 2];
    vec3 p = sun_coord(m, world, normal);
    if (max(abs(p.x), abs(p.y)) >= 1.0) return 1.0;
    p.xy = 0.5 * p.xy + 0.5;
    if (people) return sun_spots(i, vec3(p.xy, clamp(p.z, 0.0, 1.0)), float(i - 2));
    // How much the surface's depth changes from one map point to the next, both ways together. A corner goes over from lit to shaded within that, or within
    // half of the allowance against false shade where that is less: the side of a kerb must not get shade from its own top. Close to a right angle to the
    // light it would have no end: 18 is as steep as it gets.
    float facing = dot(surface, m.slope[2].xyz), over = 1.0 / max(max(abs(facing), length(surface) / 18.0), 1e-20);
    float slope = (abs(dot(surface, m.slope[0].xyz)) + abs(dot(surface, m.slope[1].xyz))) * over;
    // The step along the normal brings the place off its surface, towards the light or, where that shines on the other side, away from it.
    float off = m.bias.x * m.slope[2].w * dot(normal, surface) * over * sign(facing);
    float width = clamp(slope, 1e-6, max(0.5 * (m.bias.y + abs(off)), 1e-6));
    // Beyond the far end of a map there is nothing in it, and beyond the near end the casters lie flat on that end. Neither shades these places: hold them far
    // enough from what the map has there that every corner is lit.
    p.z = clamp(p.z, 0.5 * width, 1.0 + width);
    return sun_share(i, p, float(i - 2), width);
}

// People have one map each, as in the game: that of the first of three balls that they are in, or else the fourth. Nothing blends there, since maps farther
// away do not all hold the same casters.
float split_sun(vec3 world, vec3 normal, vec3 surface, bool people) {
    int count = people ? min(int(lighting.splits.x), 4) : int(lighting.splits.x);
    int index = count - 1;
    float blend = 0.0;
    for (int i = 0; i < count - 1; ++i) {
        vec4 ball = lighting.sphere[i];
        vec3 delta = world - ball.xyz;
        float r2 = dot(delta, delta);
        // Independently snapped fits can leave a slit at a frustum corner.
        // Extend the *entry* by the existing blend width. Fade only on
        // exit: on entry the next map may be wholly beyond the receiver.
        bool entering = !people && dot(delta, world - lighting.eye.xyz) <= 0.0;
        float reach = ball.w + (entering && lighting.splits.y > 0.0 ? 1.0 / lighting.splits.y : 0.0);
        if (r2 >= reach * reach) continue;
        index = i;
        if (!people && lighting.splits.y > 0.0 && !entering)
            blend = clamp(1.0 - (ball.w - sqrt(r2)) * lighting.splits.y, 0.0, 1.0);
        break;
    }
    // Never leave a hard cutoff where the final square ends. Usually
    // that square starts in fog. A short-range view can end much sooner.
    float ends = 0.0;
    if (index == int(lighting.splits.x) - 1) {
        vec3 q = sun_coord(lighting.maps[index], world, normal);
        vec2 extent = abs(q.xy - lighting.people_bias.zw) * lighting.maps[index].bias.z;
        ends = smoothstep(0.96, 1.0, max(extent.x, extent.y));
        if (ends >= 1.0) return 1.0;
    }
    // The map of this place and, where they blend, the next. One loop, so that a program holds the reads once.
    float value = 1.0;
    for (int k = 0; k < 2; ++k) {
        float seen = sun_disc(index + k, world, normal, surface, people);
        if (k > 0) return mix(value, seen, blend);
        value = seen;
        if (index == count - 1) return mix(value, 1.0, ends);
        if (blend <= 0.0) return value;
        vec2 q = sun_coord(lighting.maps[index + 1], world, normal).xy;
        if (max(abs(q.x), abs(q.y)) >= 1.0) return value;
    }
    return value;
}

float sun_visibility(vec3 world, vec3 normal, vec3 surface, bool people) {
    if (lighting.splits.x >= 2.0) return split_sun(world, normal, surface, people);
    vec3 a = sun_coord(lighting.maps[0], world, normal);
    float wa = sun_weight(a);
    float near_value = 1.0;
    if (wa > 0.0) near_value = filtered_sun(near_sun, a);
    if (wa == 1.0) return near_value;

    vec3 b = sun_coord(lighting.maps[1], world, normal);
    float wb = sun_weight(b);
    float far_value = 1.0;
    if (wb > 0.0) far_value = filtered_sun(far_sun, b);
    return mix(mix(1.0, far_value, wb), near_value, wa);
}

#ifdef OWN_FIGURE_SHADOW
float sun_visibility(vec3 world, vec3 normal) { return sun_visibility(world, normal, vec3(0.0), true); }
#else
float sun_visibility(vec3 world, vec3 normal) { return sun_visibility(world, normal, vec3(0.0), false); }
#endif

#ifndef OWN_SUN_ONLY
// The light from all around: of the rooms that a place is in, or next to, and of the whole place. Each has a cube of diffuse light and one that
// is mirrored, a level of it for each third of roughness. They are mixed by their logarithm, so a dark room stays dark next to a bright yard.
layout(set = LIGHT_SET, binding = 7) uniform samplerCube rooms[17];   // each room's diffuse light, what each room mirrors, what the whole place mirrors
float room_share(uint i, vec3 at, float indoors) {
    vec3 d = at - lighting.rooms[i].center.xyz;
    vec3 rate = mix(lighting.rooms[i].fade_below.xyz, lighting.rooms[i].fade_above.xyz, greaterThanEqual(d, vec3(0.0)));
    vec3 near = 1.0 - clamp((abs(d) - lighting.rooms[i].half_size.xyz) * rate, 0.0, 1.0);
    vec2 kind = clamp(vec2(2.0 - 2.0 * indoors, 2.0 * indoors), 0.0, 1.0);
    return near.x * near.y * near.z * clamp(kind.x * lighting.rooms[i].center.w + kind.y * lighting.rooms[i].half_size.w, 0.0, 1.0);
}
vec3 around_floor(samplerCube cube, vec3 way, float level) { return max(textureLod(cube, vec3(way.xy, -way.z), level).rgb, 1e-3); }
vec3 around_log(samplerCube cube, vec3 way, float level) { return log2(around_floor(cube, way, level)); }
// A room's mirrored picture was taken from the middle of its box. What a place away from the middle mirrors is where its way meets the walls.
vec3 room_way(uint i, vec3 world, vec3 way) {
    if (lighting.rooms[i].walls[0].w <= 0.0) return way;
    vec3 rate = 1.0 / mix(way, vec3(1e-6), lessThan(abs(way), vec3(1e-6)));   // along a wall: never 0 / 0
    vec3 to = max((lighting.rooms[i].walls[0].xyz - world) * rate, (lighting.rooms[i].walls[1].xyz - world) * rate);
    return world + way * min(to.x, min(to.y, to.z)) - lighting.rooms[i].center.xyz;
}
// normal and way: unit length. diffuse: the light on a surface. mirrored: what comes from `way`. The rest is as in own_ambient.
// People's materials prefer a softer image of the room. The whole
// place and the diffuse cubes always use their original levels.
void own_around(vec3 world, vec3 normal, vec3 way, float roughness, float indoors, bool mirrors,
                float room_offset, bool mirror_dome, out vec3 dome, out vec3 diffuse, out vec3 mirrored) {
    dome = own_dome(normal);
    diffuse = dome;
    // Only the diffuse fallback for scenery includes sky in its reflection.
    bool sharp = mirrors && lighting.sun_color.w > 0.0 && lighting.mirror.z > 0.0;
    mirrored = mirrors && mirror_dome && !sharp ? own_dome(way) : vec3(0.0);
    if (lighting.sun_color.w <= 0.0) return;
    vec3 at = world + 0.05 * normal, a = vec3(0.0), b = vec3(0.0);
    float sum = 0.0, level = 3.0 * roughness;
    uint count = uint(lighting.mirror.w);
    for (uint i = 0u; i < count; ++i) {
        float share = room_share(i, at, indoors);
        if (share <= 0.0) continue;
        sum += share;
        a += share * around_log(rooms[i], normal, 0.0);
        if (sharp) b += share * around_log(rooms[8u + i], room_way(i, world, way), level + room_offset);
    }
    float rest = max(1.0 - sum, 0.0);
    if (sum == 0.0) {                      // in no room: nothing to mix, but the same least light, or a room would begin with a step
        diffuse += lighting.sun_color.w * around_floor(irradiance, normal, 0.0);
        if (sharp) mirrored = lighting.sun_color.w * around_floor(rooms[16], way, level);
        else if (mirrors) mirrored += lighting.sun_color.w * textureLod(irradiance, vec3(way.xy, -way.z), 0.0).rgb;
        return;
    }
    if (rest > 0.0) {
        a += rest * around_log(irradiance, normal, 0.0);
        if (sharp) b += rest * around_log(rooms[16], way, level);
    }
    diffuse += lighting.sun_color.w * exp2(a / (sum + rest));
    if (sharp) mirrored = lighting.sun_color.w * exp2(b / (sum + rest));
    else if (mirrors) mirrored += lighting.sun_color.w * textureLod(irradiance, vec3(way.xy, -way.z), 0.0).rgb;
}
void own_around(vec3 world, vec3 normal, vec3 way, float roughness, float indoors, bool mirrors, out vec3 diffuse, out vec3 mirrored) {
    vec3 dome;
    own_around(world, normal, way, roughness, indoors, mirrors, 0.0, true, dome, diffuse, mirrored);
}
vec3 own_ambient(vec3 world, vec3 normal) {
    vec3 diffuse, mirrored;
    own_around(world, normal, normal, 1.0, 0.5, false, diffuse, mirrored);
    return diffuse;
}

#ifndef OWN_SPOT
#include "shine.glsl"
struct Lamp {
    vec4 center;     // position, range
    vec4 color;      // colour, distance scale
    vec4 axis;       // direction, distance bias
    vec2 cone;       // cosine scale and offset
    float relative;
    uint kind;
    vec4 tangent;    // axis, half width
    vec4 edge;       // feather fractions, half height
    vec4 box[3];
    vec4 gains;      // how much of it the world gets, people, soft light, the highlight
};
layout(std430, set = 2, binding = 6) readonly buffer LocalGrid {
    Lamp lights[256];
    uint mask[82][8];   // 32 columns, 18 rows and 32 depth slices
} grid;

#ifndef ON_SCENE
#define ON_SCENE (gl_FragCoord.xy * frame.screen.zw)   // the pixel's place on the scene's picture, 0 to 1. Who draws into a picture of another size has its own
#endif
layout(std430, set = 2, binding = 13) readonly buffer LampMeter { float in_use[5], relative; } lamp_meter;   // the first of final_exposure.glsl

// What the last step will multiply the scene with once the eye is used to the place, from the meter's number for it (relative in final_exposure.glsl;
// 1.44: own::kExposureAtZero). 0: never measured.
float exposure_to_come(float relative) { return relative > 0.0 ? 100.0 * 1.44 / (relative * lighting.through_power.z) : 0.0; }

// For lamps and land whose light is given for the picture and not for the scene. As with a glow, it is the light that is right when the eye has arrived.
float relative_gain(float share) {
    float fixed_value = lighting.fallback[1].w;
    float x = abs(fixed_value);
    if (fixed_value < 0.0) {
        float to_come = exposure_to_come(lamp_meter.relative);
        if (to_come > 0.0 && !isinf(to_come)) x = to_come;
    }
    // The game adds log2(100) to the lamp EV. Final scales by middle grey
    // times eight and our diffuse light is in irradiance units.
    float gain = (100.0 * 1.44 / 3.14159265) / max(x, 1e-9);
    return 1.0 + share * (gain - 1.0);
}

// The head bends only the diffuse normal of points and boxes. Every
// lamp uses the original normal for its edge and its highlight. rim is (amount, front, AO). shine: shine_of. bounces: what the highlight is
// multiplied with, 0 for none. A rectangle lights a whole figure evenly and has no highlight; its ray is the way that it shines, so its edge light is on
// the side away from it, as in the game.
vec3 lamp_response(uint kind, vec3 ray, vec3 normal, vec3 bent, vec3 paint, vec3 view, vec3 curve, vec3 rim, Shine shine, vec3 bounces) {
    float facing = dot(normal, ray);
    float strength = mix(curve.x, 1.0, rim.z);
    vec3 highlight = vec3(0.0);
    // A box fades to zero without the backlighting of a point or spot.
    if (kind != 3u) {
        float cosine = kind == 2u ? facing : dot(bent, ray);
        float t = clamp((cosine - curve.y) / max(curve.z, 1e-6), 0.0, 1.0);
        float soft = t * t * (3.0 - 2.0 * t);
        float lit = kind == 4u ? soft : mix(curve.x, 1.0, soft);
        if (kind == 4u) strength = 1.0;
        // The soft cosine stands in for the true one here too, so there is a highlight from behind as well.
        if (lit > 0.0 && bounces.x > 0.0) highlight = bounces * shine_from(shine, normal, ray, lit) * (strength / 3.14159265);
        strength *= lit;
    }
    // The diffuse colour and the soft cosine each contain 1/pi. Our
    // target holds pi times radiance, so one division remains here.
    vec3 diffuse = (paint / 3.14159265) * strength + highlight;
    if (rim.x <= 0.0) return diffuse;
    vec3 a = normal - view * dot(normal, view);
    vec3 b = ray - view * dot(ray, view);
    float along = clamp(dot(a, b) * inversesqrt(max(dot(a, a) * dot(b, b), 1e-20)), 0.0, 1.0);
    float band = 0.5 + 0.5 * along;
    vec2 eye = frame.clip[3].xz;
    float back = clamp(dot(eye, ray.xz) * inversesqrt(max(dot(eye,eye) * dot(ray.xz,ray.xz), 1e-20)), 0.0, 1.0);
    float edge = mix(max(0.0, facing) * rim.y, 1.0, back) * mix(band * band, 1.0, rim.y);
    return diffuse + vec3((kind == 3u ? 1.0 : 3.14159265) * edge * rim.x);   // how large a rectangle looks is in its share, without 1/pi
}

// How much of a light that comes from `from` a thin surface lets through or spreads.
float through_share(vec3 normal, vec3 from) {
    vec3 half_way = normal * lighting.through.w - from;
    float turned = clamp(dot(normal, half_way) * inversesqrt(max(dot(half_way, half_way), 1e-12)), 0.0, 1.0);
    return pow(max(turned, 1e-6), lighting.through_power.x) * lighting.through.x + lighting.through.y;
}

// A rectangle that shines, such as a window, is as strong as it looks large. place: from it, along its two sides and the way that it shines, > 0.
// The solid angle, 0 to 2 pi: with r the way to a corner, atan(x y / (z r)) of the four corners, two of them negative.
float window_size(vec3 place, vec2 half_size) {
    vec4 x = place.xxxx + half_size.x * vec4(1.0, -1.0, 1.0, -1.0), y = place.yyyy + half_size.y * vec4(1.0, 1.0, -1.0, -1.0);
    vec4 part = atan(x * y / max(place.z * sqrt(x * x + y * y + place.z * place.z), 1e-9));
    return max(part.x - part.y - part.z + part.w, 0.0);
}
vec3 window_place(Lamp light, vec3 world) {
    vec3 from = world - light.center.xyz;
    return vec3(dot(from, light.tangent.xyz), dot(from, cross(light.axis.xyz, light.tangent.xyz)), dot(from, light.axis.xyz));
}
// Its angle to a surface of the world: the mean of those to its corners and its middle, each at least 0. For what a point has in N.L.
float window_cosine(Lamp light, vec3 world, vec3 normal) {
    vec3 p = window_place(light, world), n = -vec3(dot(normal, light.tangent.xyz), dot(normal, cross(light.axis.xyz, light.tangent.xyz)), dot(normal, light.axis.xyz));
    float sum = max(dot(n, p) * inversesqrt(max(dot(p, p), 1e-12)), 0.0);
    for (int i = 0; i < 4; ++i) {
        vec3 corner = p + vec3((i & 1) == 0 ? light.tangent.w : -light.tangent.w, (i & 2) == 0 ? light.edge.w : -light.edge.w, 0.0);
        sum += max(dot(n, corner) * inversesqrt(max(dot(corner, corner), 1e-12)), 0.0);
    }
    return 0.2 * sum;
}

// Whether a lamp is such a rectangle. One program of the world is for places without any, and has none of this.
bool is_window(uint kind) {
#ifdef OWN_LOOKS
    if (kCommon) return false;
#endif
    return kind == 3u;
}

// What of a lamp arrives at a place, before the angle there. way: where it comes from, unit length. Of a rectangle it is the way that it shines.
bool lamp_arrives(Lamp light, vec3 world, out vec3 way, out float share) {
    vec3 ray = light.center.xyz - world;
    way = -light.axis.xyz;
    share = 0.0;
    if (light.kind == 4u) {
        vec4 p = vec4(world, 1.0);
        vec3 q = vec3(dot(light.box[0], p), dot(light.box[1], p), dot(light.box[2], p));
        vec3 size = vec3(light.tangent.w, light.edge.w, light.center.w);
        vec3 f = smoothstep(vec3(0.0), max(light.edge.xyz, vec3(1e-5)), 1.0 - vec3(abs(q.xy), -q.z) / size);
        share = q.z <= 0.0 ? f.x * f.y * f.z : 0.0;
    } else if (is_window(light.kind)) {
        // It fades with the distance from its middle, and gives nothing behind it.
        way = light.axis.xyz;
        float q = dot(ray, ray) / (light.center.w * light.center.w), window = 1.0 - q * q;
        vec3 place = window_place(light, world);
        if (q >= 1.0 || place.z <= 0.0) return false;
        share = window * window * window_size(place, vec2(light.tangent.w, light.edge.w));
    } else {
        float d2 = dot(ray, ray);
        float radius2 = light.center.w * light.center.w;
        if (d2 >= radius2 || d2 < 1e-12) return false;
        way = ray * inversesqrt(d2);
        float cone = clamp(light.cone.y - dot(way, light.axis.xyz) * light.cone.x, 0.0, 1.0);
        float q = d2 / radius2;
        float window = cone * (1.0 - q*q);
        share = window * window / max(0.25, light.axis.w + d2 * light.color.w * light.color.w);
    }
    return share > 0.0;
}
// The lamps that may reach this pixel, 32 to a word.
uvec3 lamp_tile() {
    return uvec3(min(uvec2(ON_SCENE * vec2(32, 18)), uvec2(31, 17)), uint(min(0.5 / gl_FragCoord.w, 31.0)));
}
uint lamp_bits(uvec3 tile, uint word) { return grid.mask[tile.x][word] & grid.mask[32u + tile.y][word] & grid.mask[50u + tile.z][word]; }

// What the lamps do to a surface. shines: it mirrors something, and `shine` is shine_of. The soft light is to be multiplied with the surface's colour.
// thin: light comes through it, which no shadow stops, and which takes the same colour. The kind with a rectangle has no highlight, gives nothing
// through thin things, and never gives up its soft light. person: a part of somebody whose material is not known, lit as strongly as people are.
struct LampLight { vec3 soft, highlight, through; };
#include "lamp_shadow.glsl"
LampLight lamp_light(vec3 world, vec3 normal, bool shines, Shine shine, bool thin, bool person) {
    LampLight result = LampLight(vec3(0.0), vec3(0.0), vec3(0.0));
    uint words = uint(lighting.sun_direction.w);
    if (words == 0u) return result;
    uvec3 tile = lamp_tile();
    for (uint i = 0u; i < words; ++i) {
        for (uint bits = lamp_bits(tile, i); bits != 0u; bits &= bits - 1u) {
            uint number = 32u * i + uint(findLSB(bits));
            Lamp light = grid.lights[number];
            vec3 way;
            float share;
            if (!lamp_arrives(light, world, way, share)) continue;
            float cosine = !is_window(light.kind) ? dot(normal, way) : person ? 0.31830989 : window_cosine(light, world, normal);   // people: evenly, as in lamp_response
            if (cosine <= 0.0 && !thin) continue;
            share *= person ? light.gains.y : light.gains.x;
            if (light.relative > 0.0) share *= relative_gain(light.relative);
            vec3 color = light.color.rgb * share;
            bool marks = !is_window(light.kind) && !person;
            vec3 soft = marks ? color * light.gains.z : color;
            if (thin && marks) result.through += soft * through_share(normal, way);
            if (cosine <= 0.0) continue;
            float open = person ? 1.0 : lamp_open(number, light, world);
            result.soft += soft * (cosine * open);
            if (shines && marks && light.gains.w > 0.0) result.highlight += color * (light.gains.w * open) * shine_from(shine, normal, way, cosine);
        }
    }
    return result;
}
vec3 local_light(vec3 world, vec3 normal) { return lamp_light(world, normal, false, Shine(vec3(0.0), vec3(0.0), 0.0, 0.0, 0.0, 0.0), false, false).soft; }
// The same on people. Neither of the two marks for the soft light and the highlight counts for them.
vec3 figure_lamps(vec3 world, vec3 normal, vec3 bent, vec3 paint, vec3 view, vec3 curve, vec3 rim, Shine shine, vec3 bounces) {
    vec3 result = vec3(0.0);
    uint words = uint(lighting.sun_direction.w);
    if (words == 0u) return result;
    uvec3 tile = lamp_tile();
    for (uint i = 0u; i < words; ++i) {
        for (uint bits = lamp_bits(tile, i); bits != 0u; bits &= bits - 1u) {
            Lamp light = grid.lights[32u * i + uint(findLSB(bits))];
            vec3 way;
            float share;
            if (light.gains.y <= 0.0 || !lamp_arrives(light, world, way, share)) continue;
            share *= light.gains.y;
            if (light.relative > 0.0) share *= relative_gain(light.relative);
            result += light.color.rgb * share * lamp_response(light.kind, way, normal, bent, paint, view, curve, rim, shine, bounces);
        }
    }
    return result;
}

#endif
#endif
#ifndef OWN_SPOT
// How much of the sun reaches a place past the shadow maps' casters and the clouds.
float own_visibility(vec3 world, vec3 smooth_normal, vec3 surface, bool people) {   // surface: sun_disc
    float visibility = 1.0;
    if (lighting.scale.y > 0.0) visibility = mix(1.0, sun_visibility(world, smooth_normal, surface, people), lighting.scale.y);
    if (lighting.fade.x > 0.0 && visibility > 0.0) visibility *= cloud_light(world);
    return visibility;
}

float own_visibility(vec3 world, vec3 smooth_normal) { return own_visibility(world, smooth_normal, vec3(0.0), false); }

#ifndef OWN_SUN_ONLY
// The receiver offset follows the stored normal for solids, including bumps.
// People and transparent surfaces use their smooth normal.
float sun_reaches(vec3 world, vec3 normal, vec3 smooth_normal, bool people) {
    return dot(normal, lighting.sun_direction.xyz) > 0.0 ? own_visibility(world, smooth_normal, vec3(0.0), people) : 1.0;
}
float sun_reaches(vec3 world, vec3 normal, vec3 smooth_normal) { return sun_reaches(world, normal, smooth_normal, false); }
#ifndef OWN_SPOT
// The light of a glow that is given as it is shown (own::Material::glow_as_shown). exposure: what the last step will multiply the scene with once the
// eye is used to the place. On the way there a lamp is as much too bright or too dark as all around it. 0 where that is not known yet, in the first
// picture of a view: then there is none, because a wrong one would flash.
vec3 shown_glow(vec3 glow, float exposure) {
    return exposure > 0.0 ? min(glow * (lighting.through_power.y / exposure), vec3(65000.0)) : vec3(0.0);
}

// The sun that comes through a thin surface from its other side, or spreads in it. visibility: of the sun on the side that it shines on.
vec3 through_light(vec3 normal, float visibility) {
    return lighting.sun_color.rgb * (through_share(normal, lighting.sun_direction.xyz) * max(visibility, lighting.through.z) * lighting.scale.x);
}
#endif
// The colour of the shade at a place, and how strong it is (w). Once for a pixel, whatever it asks sun_and_shade.
vec4 shade_at(vec3 world) {
    vec3 tint = lighting.tint.rgb;
    float gain = lighting.sky_color.w;
    if (lighting.eye.w > 0.0) {
        float travel = (distance(world, lighting.eye.xyz) - lighting.distant.w) * lighting.eye.w;
        float t = pow(clamp(travel, 0.0, 1.0), lighting.scale.w);
        tint = mix(tint, lighting.distant.rgb, t);
        gain = mix(gain, lighting.ground_color.w, t);
    }
    return vec4(tint, gain);
}
vec3 sun_and_shade(vec4 shaded, float cosine, float visibility) {
    float direct = cosine * visibility;
    float shade = (1.0 - direct) * (1.0 - min(visibility, cosine / lighting.tint.w));
    return direct + shade * shaded.w * shaded.rgb;
}
// lamps: their soft light.
vec3 own_light(vec4 shaded, vec3 normal, vec3 ambient, float visibility, vec3 lamps) {
    float cosine = clamp(dot(normal, lighting.sun_direction.xyz), 0.0, 1.0);
    return (ambient + lamps + lighting.sun_color.rgb * sun_and_shade(shaded, cosine, visibility)) * lighting.scale.x;
}
vec3 own_light(vec3 world, vec3 normal, vec3 ambient, float visibility) { return own_light(shade_at(world), normal, ambient, visibility, local_light(world, normal)); }
vec3 own_light(vec3 world, vec3 normal, vec3 smooth_normal) {
    return own_light(world, normal, own_ambient(world, normal), sun_reaches(world, normal, smooth_normal));
}
vec3 own_light(vec3 world, vec3 normal) { return own_light(world, normal, normal); }
#endif
#endif
