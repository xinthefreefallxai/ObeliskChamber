#version 450
#extension GL_GOOGLE_include_directive : require
#include "frame.glsl"
#include "particles.glsl"
#define OWN_SUN_ONLY
#define OWN_FEW_SUN_READS
#include "lighting.glsl"
layout(std430, set = 3, binding = 2) readonly buffer Particles { Particle particles[]; };
layout(std430, set = 3, binding = 3) readonly buffer AllAxes { Axes axes[]; };
layout(std430, set = 3, binding = 4) readonly buffer Mesh { uint vertices[]; };   // ParticleMesh::Vertex, ten words
layout(std430, set = 3, binding = 7) readonly buffer InOrder { uint in_order[]; };   // numbers of particles, the farthest first
layout(std430, set = 3, binding = 9) readonly buffer BandPoints { BandPoint band_points[]; };
const uint kBandPiece = 0x80000000u, kAcross = 0x40000000u;   // in in_order: it is a point's number, and the piece from there to the next one is drawn
invariant gl_Position;   // what is drawn once more (particles_floor.frag) passes the same depth test
layout(location = 0) flat out vec4 v_color0;      // w: alpha
layout(location = 1) flat out vec4 v_color1;
layout(location = 2) out vec4 v_uv01;
layout(location = 3) out vec4 v_uv2;              // z: the distance for the soft edge, w: param
layout(location = 4) out vec3 v_world;
layout(location = 5) out vec3 v_normal;
layout(location = 5, component = 3) out float v_sun;   // how much of the sun reaches this corner, for kShadowTwice
layout(location = 6) out vec4 v_mesh_color;
layout(location = 7) flat out uint v_look;
layout(location = 8) out vec4 v_tangent;
layout(location = 9) out float v_fade;            // the last factor of the alpha
layout(location = 10) out float v_round;          // and one of the colour, for kRound
layout(location = 11) out vec4 v_next;             // where textures 0 and 2 show their next cells, for kPatternFlow
layout(location = 12) flat out vec4 v_near;        // Emitter::fades_near and its distances. w: how much of the way to v_next is done
layout(location = 13) flat out vec4 v_went;        // running.glsl
layout(location = 14) flat out vec4 v_up;          // the third axis of a mesh that has no tangents. w: 1 for such a mesh
layout(set = 3, binding = 5) uniform sampler2D u_depth;

#define LOOK looks[l]

float value(uint i) { return uintBitsToFloat(vertices[i]); }

vec3 unit(vec3 v, vec3 otherwise) {
    float s = dot(v, v);
    return s > 1e-12 && !isinf(s) ? v / sqrt(s) : otherwise;
}

vec3 lying(vec3 v) { return vec3(v.x, v.z, -v.y); }

// How much of a circle around a corner is not behind something.
float free_around(uint l, vec4 h) {
    float wide = looks[l].corner_soft[1], own = h.w * push.right.w / max(push.right.w + looks[l].corner_soft[0] * wide, 1e-9), sum = 0.0;
    vec2 shown = vec2(push.to_stored[0].w, push.to_stored[1].w);
    ivec2 last = ivec2(vec2(textureSize(u_depth, 0)) * shown) - 1;
    if (h.w <= 0.0) return 1.0;
    for (int i = 0; i < 16; ++i) {
        float a = float(i) * kTau / 16.0;
        vec2 uv = 0.5 + (0.5 * h.xy * vec2(1.0, frame.jitter.w) + wide * vec2(cos(a), sin(a))) / h.w;
        float depth = texelFetch(u_depth, clamp(ivec2(floor(uv * vec2(textureSize(u_depth, 0)))), ivec2(0), last), 0).r;
        sum += clamp((depth > push.up.w ? push.right.w / (depth - push.up.w) : 1e9) - own, 0.0, 1.0);
    }
    return sum / 16.0;
}

// How much of a particle shows when those beyond their emitter do not: a ring of dust then has no back that is seen through its front. One that stands in
// the emitter's middle has no side. The game's sum has no number for it, which counts as none of it: a sunbeam of one piece is there only from near by.
float on_near_side(uint l, vec3 at, vec3 middle) {
    vec3 to_eye = frame.eye.xyz - middle, forward = unit(to_eye, vec3(0.0, 1.0, 0.0)), side = unit(at - middle, vec3(0.0));
    float turn = acos(clamp(dot(forward, side), -1.0, 1.0)), seam = LOOK.near_side * kTau / 1440.0;
    float s = side == vec3(0.0) ? 0.0 : clamp((kTau / 4.0 + seam - turn) / max(kTau / 4.0 - seam, 1e-6), 0.0, 1.0);
    return 1.0 + clamp(length(to_eye) / max(LOOK.near_from, 1e-6), 0.0, 1.0) * (s * s * (3.0 - 2.0 * s) - 1.0);
}

// How much of a square around a light far away, `share` of the picture wide, has nothing before it. What lies outside of the picture counts as its edge.
float uncovered(vec3 light, float share) {
    vec4 h = to_clip(light);
    vec2 size = vec2(textureSize(u_depth, 0)), shown = floor(size * vec2(push.to_stored[0].w, push.to_stored[1].w));   // of the split view, only a half is drawn
    float wide = max(floor(size.x * share), 1.0), free = 0.0;
    vec2 middle = h.w > 0.0 ? (0.5 + 0.5 * h.xy / h.w * vec2(1.0, frame.jitter.w)) * size : vec2(0.0);
    for (int i = 0; i < 256; ++i) {
        vec2 at = middle + ((vec2(i & 15, i >> 4) + 0.5) / 16.0 - 0.5) * wide;
        if (texelFetch(u_depth, ivec2(clamp(floor(at), vec2(0.0), shown - 1.0)), 0).r <= 1e-5) free += 1.0 / 256.0;
    }
    return free;
}

// Which way a band is wide at one of its points, of length 1. across: for the second time that it is drawn.
vec3 band_side(uint facing, bool across, vec3 way, vec3 axis, vec3 along_side, vec3 at, vec3 back) {
    vec3 none = vec3(0.0);
    if (facing == 0u) return unit(cross(way, back), none);
    if (facing == 1u) {
        vec3 side = unit(cross(unit(along_side, none), unit(frame.eye.xyz - at, back)), none);
        return across ? unit(cross(side, way), none) : side;
    }
    if (facing == 2u) {
        vec3 side = unit(cross(way, axis), none);
        return across ? unit(cross(side, way), none) : side;
    }
    if (facing == 3u) return across ? unit(cross(way, axis), none) : -unit(axis, none);
    if (facing == 5u) return unit(along_side, none);
    vec3 side = unit(along_side, none), edge = unit(cross(side, way), none), wide = unit(cross(way, back), none);
    float turn = (acos(min(abs(dot(wide, edge)), 1.0)) + acos(min(abs(dot(way, back)), 1.0))) * 4.0 / kTau;
    vec3 normal = unit(edge * (2.0 - turn) + side * turn, none);
    return across ? unit(cross(way, normal), none) : -normal;
}

// What of a shape's own colour is taken, as ParticleInput says. particle_color.glsl does the same for a texture.
vec3 taken_color(uint from, vec4 t) { return from == 0u ? t.rgb : from == 1u ? vec3(1.0) : from == 2u ? 1.0 - t.rgb : from == 3u ? t.aaa : 1.0 - t.aaa; }
float taken_alpha(uint from, vec4 t) { return from == 0u ? t.a : from == 1u ? 1.0 : from == 2u ? 1.0 - t.a : from == 3u ? t.r : 1.0 - t.r; }

// The place in picture k that belongs to uv of the shape, before the picture itself moves. One of kMirrored is a ball's inside as the surface shows it to the
// eye. There the surface never turns further from the eye than 0.2, as in the game, and a plain square's is half a picture further along.
vec2 laid_on(uint l, uint k, vec2 uv, vec2 size, vec3 right, vec3 up, vec3 back) {
    if ((LOOK.picture[k].flags & kBySizeX) != 0u) uv.x *= size.x;
    if ((LOOK.picture[k].flags & kBySizeY) != 0u) uv.y *= size.y;
    if ((LOOK.picture[k].flags & kMirrored) == 0u) return uv;
    vec3 e = unit(v_world - frame.eye.xyz, -back), n = vec3(dot(right, v_normal), dot(up, v_normal), clamp(dot(back, v_normal), 0.2, 1.0));
    e = vec3(dot(right, e), dot(up, e), dot(back, e));
    vec3 way = e - 2.0 * dot(e, n) * n;
    vec2 at = way.xy / (2.0 * max(length(way + vec3(0.0, 0.0, 1.0)), 1e-6));
    return (LOOK.picture[k].flags & kOnShape) != 0u ? vec2(0.5 + at.x, 0.5 - at.y) : vec2(1.0 + at.x, at.y);
}

void main() {
    uint number = in_order[gl_InstanceIndex];
    bool band = (number & kBandPiece) != 0u;       // then the shape is the square: x goes along the piece, y across it
    BandPoint point;
    if (band) {
        point = band_points[(number & ~(kBandPiece | kAcross)) + (value(uint(gl_VertexIndex) * 10u) > 0.0 ? 1u : 0u)];
        number = point.band;
    }
    Particle p = particles[number];
    uint l = emitters[p.emitter].look;
    uint at = uint(gl_VertexIndex) * 10u;
    vec3 place = vec3(value(at), value(at + 1u), value(at + 2u)), normal = vec3(value(at + 3u), value(at + 4u), value(at + 5u));
    vec2 uv = vec2(value(at + 6u), value(at + 7u));
    if (at < 60u && !band) {                       // the game cuts squares to where their pictures have something, before a picture turns or moves
        place.xy = mix(vec2(LOOK.cut[0], LOOK.cut[1]), vec2(LOOK.cut[2], LOOK.cut[3]), place.xy + 0.5);
        uv = vec2(0.5 + place.x, 0.5 - place.y);
    }
    vec4 tangent = unpackSnorm4x8(vertices[at + 9u]);
    // The texture bends the normal of a mesh that has no tangents along the mesh's own right and up.
    vec3 upwards = vec3(0.0, 1.0, 0.0);
    bool bare = tangent.w == 0.0;
    if (bare) tangent.xyz = vec3(1.0, 0.0, 0.0);
    float age = p.age, life = abs(p.life), r = p.random.x;

    float amount = wave(l, age, r);
    vec3 size = vec3(p.size[0], p.size[1], p.size[2]) * curve(l, 4u, age, life, r) * vec3(emitters[p.emitter].size[0], emitters[p.emitter].size[1], emitters[p.emitter].size[2]);
    if ((LOOK.flags & kWaveSize) != 0u) size *= vec3(amount, high_wave(l, age, r), amount);
    float offset = LOOK.offset * ((LOOK.more & kOffsetBySize) != 0u ? size.x : 1.0);
    vec3 ball = at < 60u ? vec3(place.x, -place.y, 1.0) : normal;   // for kRound
    place.xy += 0.5 * vec2(LOOK.centre[0], LOOK.centre[1]);
    place *= size;
    // The normal and the tangent stay as the shape has them, also where its size stretches it, as in the game.
    if (LOOK.facing == 4u && !band) {   // it lies down first: what turns then turns on the ground
        place = lying(place);
        normal = lying(normal);
        tangent.xyz = lying(tangent.xyz);
        upwards = lying(upwards);
        ball = lying(ball);
    }

    vec3 right = push.right.xyz, up = push.up.xyz, back = cross(right, up), eye = frame.eye.xyz;
    // Those on the picture are seen in the game's flat view: no part of them is larger as it is nearer, and each corner is cut by itself where that view ends.
    // Their place is on a plane, so they bring their depth along. The eye is where the view begins, before the picture's middle: what turns to it is seen
    // from the side near the picture's edges.
    bool flat_view = emitters[p.emitter].share != 0.0 && (LOOK.more & (kSunFlare | kMoonFlare)) == 0u && !band;
    if (flat_view) eye = emitters[p.emitter].place + back * (axes[p.axes].depth / emitters[p.emitter].share);
    vec3 to_eye = unit(eye - p.place, back);
    uint facing = band ? 0u : LOOK.facing;
    // Upright ones stand along the world's y, turned with the picture (7) or to the eye (2). `right` is level where one looks straight up or down.
    bool upright = facing == 2u || facing == 7u;
    vec3 level = facing == 2u ? to_eye : back;
    level = unit(vec3(level.z, 0.0, -level.x), right);
    if (LOOK.turn != 0u) {
        vec3 a = turn_angles(l, age, p.random.xyz, vec3(p.turn[0], p.turn[1], p.turn[2]));
        // Their way to the camera is a part of their own turn: one that leans does it to the same side of the world wherever it is seen from.
        if (upright) {
            a.y += atan(-level.z, level.x);
            level = vec3(1.0, 0.0, 0.0);
        }
        place = turned(place, LOOK.turn, a);
        normal = turned(normal, LOOK.turn, a);
        ball = turned(ball, LOOK.turn, a);
        tangent.xyz = turned(tangent.xyz, LOOK.turn, a);
        upwards = turned(upwards, LOOK.turn, a);
    }

    vec3 x = right, y = up, z = back;
    if (facing == 0u && !band && (LOOK.more & (kSunFlare | kMoonFlare)) != 0u) {   // of all that face the camera only these turn with their emitter
        x = mat3(right, up, back) * axes[p.axes].x;
        y = mat3(right, up, back) * axes[p.axes].y;
        z = mat3(right, up, back) * axes[p.axes].z;
    } else if (facing == 1u) {
        z = to_eye;
        x = unit(cross(up, z), right);
        y = cross(z, x);
    } else if (upright) {
        x = level;
        y = vec3(0.0, 1.0, 0.0);
        z = cross(x, y);
    } else if (facing == 3u || facing == 4u) {
        x = axes[p.axes].x;
        y = axes[p.axes].y;
        z = axes[p.axes].z;
    } else if (facing == 5u || facing == 6u) {
        y = unit(p.way * 1024.0, axes[p.axes].y);   // one that rests has a very short way
        vec3 other = facing == 5u ? back : axes[p.axes].y;   // the same for the whole picture, not for each its own way to the camera
        if (facing == 6u && dot(cross(y, other), cross(y, other)) < 1e-10) other = axes[p.axes].z;
        x = unit(cross(y, other), right);
        z = cross(x, y);
    }
    vec3 centre = p.place, corner = x * place.x + y * place.y + z * place.z;
    float far = distance(p.place, frame.eye.xyz), part = 0.0;
    vec2 across = uv;
    if (band) {
        // Its own places. The emitter's is p.place.
        vec3 way = unit(point.way, vec3(0.0)), side = band_side(emitters[p.emitter].facing, (in_order[gl_InstanceIndex] & kAcross) != 0u, way, p.way, point.side, point.place, back);
        bool first = value(at + 1u) > 0.0;         // the edge where the textures begin
        part = point.number / max(emitters[p.emitter].size[0] - 1.0, 1.0);
        corner = side * (first ? 0.5 : -0.5) * point.width * mix(emitters[p.emitter].size[1], emitters[p.emitter].size[2], part);
        centre = point.place;
        across = vec2(first ? 0.0 : 1.0, 0.0);
        normal = emitters[p.emitter].facing == 4u ? cross(way, side) : cross(side, way);
        tangent = vec4(-side, 1.0);
        x = vec3(1.0, 0.0, 0.0);
        y = vec3(0.0, 1.0, 0.0);
        z = vec3(0.0, 0.0, 1.0);
    }
    bool small = (LOOK.flags & kSmallNear) != 0u, large = (LOOK.flags & kLargeFar) != 0u;
    if (band) small = large = false;
    vec3 drawn_out = vec3(0.0);
    if (LOOK.stretch != 0.0 && !band) drawn_out = p.way * (dot(unit(corner, vec3(0.0)), unit(p.way, vec3(0.0))) * LOOK.stretch);
    float grown = 1.0;
    if (small && (!large || far <= LOOK.size_at[0])) grown = min(far, LOOK.size_at[0]) / max(LOOK.size_at[0], 1e-6);
    else if (large) grown = max(far, LOOK.size_at[1]) / max(LOOK.size_at[1], 1e-6);
    corner *= grown;
    if ((LOOK.flags & kTowardsCamera) != 0u) {
        centre += to_eye * offset;
        if ((LOOK.flags & kSameSize) != 0u) corner *= distance(centre, frame.eye.xyz) / max(far, 1e-6);
    }
    corner += drawn_out * grown;
    if ((LOOK.more & kLevelPick) != 0u && !band) {          // by three times 1/72 of half the picture's width where the lens is as soft as it gets
        float ahead = max(dot(frame.clip[3], vec4(centre, 1.0)), 1e-3), wide = length(corner);
        float soft = abs(clamp((1.0 - push.focus.y / ahead) * push.focus.x, -1.0, 1.0));
        if (wide > 0.0) corner += corner / wide * (soft * ahead / (24.0 * length(frame.clip[0].xyz)));
    }
    float nearer = flat_view ? dot(corner, back) : 0.0;
    if (flat_view) corner -= back * nearer;
    v_world = centre + corner;
    v_normal = unit(x * normal.x + y * normal.y + z * normal.z, z);
    // Each corner for itself, as in the game: smoke that stands in the ground is darker above it, too, because its lower corners are in the shade.
    v_sun = (LOOK.flags & kLit) != 0u && (LOOK.more & kShadowTwice) != 0u ? own_visibility(v_world, v_normal) : 1.0;
    v_tangent = vec4(x * tangent.x + y * tangent.y + z * tangent.z, tangent.w);
    v_up = vec4(x * upwards.x + y * upwards.y + z * upwards.z, bare ? 1.0 : 0.0);
    gl_Position = to_clip(v_world);

    float distance_seen = gl_Position.w;           // what the depth test and the soft edge see
    bool farther = (LOOK.more & kSeenFarther) != 0u;
    if (farther || ((LOOK.flags & kTowardsCamera) == 0u && offset != 0.0)) {
        if ((LOOK.flags & kTowardsCamera) == 0u) distance_seen -= offset;
        if (farther) distance_seen /= 0.9;         // the game takes 0.01 from a depth of 0.1 over the distance
        // What is nearer than that has a depth that no picture has, and is not seen, as in the game. A band would be pulled along by a corner that is gone.
        float seen_at = push.right.w / (abs(distance_seen) > 1e-6 ? distance_seen : 1e-6) + push.up.w;
        if (gl_Position.w > 0.0) gl_Position.z = gl_Position.w * (!band ? seen_at : distance_seen > 0.0 ? min(seen_at, 1.0) : 1.0);
    }
    if (flat_view) gl_Position.z = gl_Position.w * (axes[p.axes].depth - nearer * emitters[p.emitter].share);
    if ((LOOK.more & kOwnDepth) != 0u) gl_Position.z = gl_Position.w * LOOK.depth;

    v_round = 1.0;
    if ((LOOK.more & kRound) != 0u && !band) v_round = clamp(dot(unit(x * ball.x + y * ball.y + z * ball.z, z), vec3(0.0, 0.7071068, 0.7071068)), 0.3, 1.0);
    v_fade = emitters[p.emitter].fade;
    if (band) v_fade *= mix(emitters[p.emitter].ends[0], emitters[p.emitter].ends[1], part);
    else if ((LOOK.flags & kWaveAlpha) != 0u) v_fade *= amount;
    float ahead = dot(frame.clip[3], vec4(band ? point.place : centre, 1.0));   // where it is seen, after its move to the camera
    if ((LOOK.flags & kTowardsCamera) == 0u && offset != 0.0 && !band && ahead > 0.0) {
        // The game takes the distance back out of a depth that it has moved, and moves it by far more than the distance: some fade in much later, some never.
        float moved = push.right.w / ahead + push.up.w;
        moved += offset / ahead * (moved - 1.0) - push.up.w;
        ahead = moved > 0.0 ? push.right.w / moved : -1.0;
    }
    float open = 1.0;
    if ((LOOK.flags & kNearFade) != 0u) open *= within(ahead, LOOK.near_fade[0], LOOK.near_fade[1]);
    if ((LOOK.flags & kFarFade) != 0u) open *= 1.0 - within(ahead, LOOK.far_fade[0], LOOK.far_fade[1]);
    v_fade *= open;
    if ((LOOK.flags & kCornerAngleFade) != 0u) {
        float seen = within(abs(dot(v_normal, unit(eye - v_world - back * nearer, back))), LOOK.angle_fade[0], LOOK.angle_fade[1]);
        v_fade *= seen * seen * (3.0 - 2.0 * seen);
    }
    if ((LOOK.flags & kCornerSoft) != 0u) v_fade *= free_around(l, gl_Position);
    if ((LOOK.flags & kNearSide) != 0u && !band) {
        float seen = on_near_side(l, centre, emitters[p.emitter].place);
        v_fade *= seen;
        open = min(open, seen);
    }
    // Nowhere, also for those that do not look at their alpha. A piece of a band has two ends, and one alone must not go: it would pull the piece along.
    if (!band && !(open > 0.0)) gl_Position = vec4(2.0, 2.0, 0.0, 1.0);

    if ((LOOK.more & (kSunFlare | kMoonFlare)) != 0u && !band) v_fade *= uncovered(emitters[p.emitter].place, emitters[p.emitter].share);

    v_near.xyz = vec3(emitters[p.emitter].fades_near, emitters[p.emitter].near_begins, emitters[p.emitter].near_ends);
    v_color0 = emitters[p.emitter].color[0];
    v_color1 = emitters[p.emitter].color[1];
    if (!band) {                                   // a band's has them already
        v_color0 *= vec4(curve(l, 0u, age, life, r) * LOOK.color_scale, curve(l, 2u, age, life, r).x);
        v_color1 *= vec4(curve(l, 1u, age, life, r) * LOOK.color_scale, curve(l, 3u, age, life, r).x);
        v_color0 *= vec4(unpackHalf2x16(axes[p.axes].red_green), unpackHalf2x16(axes[p.axes].blue_alpha));
    }
    v_uv01 = vec4(0.0);
    v_uv2 = vec4(0.0, 0.0, distance_seen, curve(l, 5u, age, life, r).x);
    float edge = band ? 0.0 : 1.0;
    vec3 along = band ? point.along : uv.yyy;
    vec2 at0 = laid_on(l, 0u, vec2(across.x, along.x), size.xy, right, up, back), at2 = laid_on(l, 2u, vec2(across.x, along.z), size.xy, right, up, back);
    if ((LOOK.pictures & 1u) != 0u) v_uv01.xy = picture_uv(l, 0u, at0, age, life, p.random, edge);
    if ((LOOK.pictures & 2u) != 0u) v_uv01.zw = picture_uv(l, 1u, laid_on(l, 1u, vec2(across.x, along.y), size.xy, right, up, back), age, life, p.random, edge);
    if ((LOOK.pictures & 4u) != 0u) v_uv2.xy = picture_uv(l, 2u, at2, age, life, p.random, edge);
    v_next = vec4(0.0);
    v_near.w = 0.0;
    if ((LOOK.more & kPatternFlow) != 0u) {
        v_next = vec4(picture_uv(l, 0u, at0, age, life, p.random, edge, true), picture_uv(l, 2u, at2, age, life, p.random, edge, true));
        v_near.w = clamp(age / max(life, 1e-6) * float(LOOK.picture[0].patterns) - float(cell(l, 0u, age, life, r)), 0.0, 1.0);
    }
    v_mesh_color = unpackUnorm4x8(vertices[at + 8u]);
    v_mesh_color = vec4(taken_color(LOOK.shape_color, v_mesh_color), taken_alpha(LOOK.shape_alpha, v_mesh_color));
    v_look = l;
    bool slides = false;                           // one of its textures does
    for (uint k = 0u; k < 3u; ++k) slides = slides || ((LOOK.pictures >> k & 1u) != 0u && LOOK.picture[k].shift_speed != vec2(0.0));
    vec3 goes = flat_view ? p.way - back * dot(p.way, back) : p.way;
    v_went = (LOOK.more & kTellsMotion) != 0u ? vec4(emitters[p.emitter].moved.xyz, 1.0) : vec4(band || p.life < 0.0 ? vec3(0.0) : goes, slides ? 1.0 : 0.0) * emitters[p.emitter].went;
}
