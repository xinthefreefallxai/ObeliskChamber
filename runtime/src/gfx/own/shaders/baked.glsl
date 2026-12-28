// Things whose whole movement is stored in pictures (Sway in nxrt/own_materials.h): a crowd, a stone hand, something that melts. A row of the pictures
// is a moment and nothing is mixed between two moments. The numbers in them are centimetres with the height in z, and turns.
#extension GL_EXT_nonuniform_qualifier : require
layout(set = 1, binding = 0) uniform sampler2D pictures[];
const uint kSwaySoft = 4u, kSwayPieces = 5u, kSwayMelted = 6u;

vec4 baked_texel(uint number, vec2 at) {   // the nearest one. The pictures repeat
    ivec2 size = textureSize(pictures[nonuniformEXT(number)], 0);
    return texelFetch(pictures[nonuniformEXT(number)], min(ivec2(fract(at) * vec2(size)), size - 1), 0);
}

// The point that a piece turns round. Two halves are x and y of it, or of its direction when it is far away. The bits of the other two make one long
// number: the third part, or the distance.
vec3 piece_pivot(uvec2 packed_halves) {
    vec2 first = unpackHalf2x16(packed_halves.x), second = unpackHalf2x16(packed_halves.y);
    if (abs(first.y) <= 0.001) return vec3(first.x, second);
    uvec2 h = uvec2(packed_halves.x, packed_halves.y) >> 16;
    h = h & 0x8000u | h << 2 & 0x7ff8u;
    float whole = uintBitsToFloat((h.x << 13) + h.y << 3);
    if (abs(second.y) < 2.0) return vec3(first.x, whole, second.x);
    return vec3(first.x, sqrt(max(1.0 - first.x * first.x - second.x * second.x, 0.0)), second.x) * whole;
}
// A turn of which only three parts are stored. which: the one that is missing, the largest.
vec4 piece_turn(vec3 t, int which) {
    float last = sqrt(max(1.0 - dot(t, t), 0.0));
    if (which == 0) return vec4(t.xzy, -last);
    if (which == 1) return vec4(last, -t.z, -t.y, -t.x);
    if (which == 2) return vec4(t.x, -last, t.yz);
    if (which == 3) return vec4(t.x, t.z, -last, t.y);
    return vec4(t, last);
}
vec3 turned(vec4 q, vec3 v) { return v + 2.0 * cross(q.xyz, cross(q.xyz, v) + q.w * v); }

struct Baked { vec3 place, normal, tangent, color; };
// place, normal, tangent: the mesh's. column: where in the pictures the vertex is.
Baked baked(uint index, vec3 place, vec3 normal, vec3 tangent, vec2 column, uvec2 pivot) {
    uint sway = materials[index].sway;
    vec4 how = materials[index].extra[0];
    Baked b = Baked(vec3(0.0), normal, tangent, materials[index].extra[1].rgb);
    if (materials[index].color[1] == 0u) return b;       // without its picture all of it goes into one point
    vec2 at = column + vec2(0.0, how.x);
    if (materials[index].color[3] != 0u) b.color *= baked_texel(materials[index].color[3], at).rgb;
    if (sway == kSwayMelted) {
        vec4 where = baked_texel(materials[index].normal[1], at);
        at = where.xz + where.yw * how.w;
    }
    vec4 moved = baked_texel(materials[index].color[1], at), q = baked_texel(materials[index].color[2], at);
    vec3 way = (moved.xzy * how.z + how.y) * 0.01;
    if (sway == kSwayPieces) {
        q = piece_turn(q.xyz, int(moved.w * 4.0));
        b.place = turned(q, place - piece_pivot(pivot)) + way;
        b.normal = turned(q, normal);
        b.tangent = turned(q, tangent);
        return b;
    }
    b.place = sway == kSwaySoft ? place + way : way;
    vec3 n = vec3(2.0 * (q.x * q.z + q.y * q.w), 1.0 - 2.0 * (q.x * q.x + q.y * q.y), 2.0 * (q.y * q.z - q.x * q.w));
    vec3 t = vec3(1.0 - 2.0 * (q.y * q.y + q.z * q.z), 2.0 * (q.x * q.z - q.y * q.w), 2.0 * (q.x * q.y + q.z * q.w));
    if (dot(n, n) > 1e-12) b.normal = normalize(n);
    b.tangent = sway == kSwaySoft && dot(tangent, tangent) > 1e-12 && dot(t, t) > 1e-12 ? normalize(t) : vec3(0.0);
    return b;
}
