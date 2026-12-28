// The wind in cloth, leaves and grass, as the game has it: a vertex moves by where it is, by the clock, and by how loose it hangs.
// It needs material.glsl's Material. motion_sway.vert asks it for the last frame's place too, so all that changes with time comes in Air.
struct Air {
    vec4 wind;            // its way and its strength
    vec3 eye;             // the camera's place
    float time;           // the game's clock for what moves by itself, seconds
    bool before;          // the last frame's pushes. Only motion_sway.vert has them
};
const uint kSwayNone = 0u, kSwayCloth = 1u, kSwayLeaf = 2u, kSwayGrass = 3u;   // the others: baked.glsl

// Cloth: waves that run along the wind and push the cloth along its normal and the wind.
vec3 cloth_wave(Air air, vec3 at, vec3 push_way, vec4 wave, float gust, float loose) {
    float phase = gust * ((at.x + at.y + at.z) * wave.w + air.time) + dot(at, air.wind.xyz) * wave.w;
    return push_way * (gust * loose * wave.y * sin(phase));
}

#ifndef OWN_NO_GRASS
// Grass far away is a card that shows its face to the camera, wherever it stands. x and y: the axes of its matrix, at: the vertex in its own space. Its
// normal does not turn with it. clip: FrameUniforms' clip or previous. Its jitter makes no difference.
bool is_card(uint index) { return index != kNoMaterial && materials[index].sway == kSwayGrass && materials[index].extra[3].y > 0.5; }
vec3 card_to_camera(vec4 clip[4], vec3 place, vec3 x, vec3 y, vec3 at) {
    vec3 ahead = clip[3].xyz;
    ahead = normalize(dot(ahead, ahead) > 1e-12 ? ahead : -clip[2].xyz);   // a camera without perspective has it only in its depth
    vec3 right = normalize(cross(ahead, cross(clip[0].xyz, ahead)));
    return place + right * (at.x * length(x)) + cross(right, ahead) * (at.y * length(y));
}
#endif

// How people push plants aside (own_pushes.h). A cell for each 10 cm: its way with its strength, 1 is 1024, and how high the foot stands that pushed.
#ifndef OWN_PUSHES_SET
#define OWN_PUSHES_SET 3
#endif
#ifdef OWN_PUSHES_BEFORE
layout(std430, set = 1, binding = 3) readonly buffer Pushes { vec2 corner; float grass, leaves; uvec2 cells[]; } pushes;
layout(std430, set = 1, binding = 4) readonly buffer PushesBefore { vec2 corner; float grass, leaves; uvec2 cells[]; } pushes_before;
vec4 push_head(bool before) { return before ? vec4(pushes_before.corner, pushes_before.grass, pushes_before.leaves) : vec4(pushes.corner, pushes.grass, pushes.leaves); }
uvec2 push_cell(bool before, int i) { return before ? pushes_before.cells[i] : pushes.cells[i]; }
#else
layout(std430, set = OWN_PUSHES_SET, binding = 2) readonly buffer Pushes { vec2 corner; float grass, leaves; uvec2 cells[]; } pushes;
vec4 push_head(bool before) { return vec4(pushes.corner, pushes.grass, pushes.leaves); }
uvec2 push_cell(bool before, int i) { return pushes.cells[i]; }
#endif
vec3 plant_push(bool before, vec2 corner, vec2 at) {
    const float kCell = 0.1, kWide = 256.0;
    if (any(lessThan(at, corner + kCell)) || any(greaterThan(at, corner + (kWide - 1.0) * kCell))) return vec3(0.0);
    vec2 t = at / kCell - 0.5, low = floor(t), f = t - low;
    vec3 sum = vec3(0.0);
    float felt = 0.0;
    for (int i = 0; i < 4; ++i) {
        ivec2 o = ivec2(i & 1, i >> 1), at_cell = (ivec2(low) + o) & 255;
        uvec2 cell = push_cell(before, at_cell.y * 256 + at_cell.x);
        vec2 way = unpackSnorm2x16(cell.x) * (32767.0 / 1024.0);
        float share = (o.x == 1 ? f.x : 1.0 - f.x) * (o.y == 1 ? f.y : 1.0 - f.y), weight = share * dot(way, way);
        sum += vec3(way * share, uintBitsToFloat(cell.y) * weight);   // cells that nobody touched do not know a height
        felt += weight;
    }
    return felt > 0.0 ? vec3(sum.xy, sum.z / felt) : vec3(0.0);
}
// The angle that a push bends a plant by, and the way: half of it counts, and no more than a half along each axis.
float push_angle(vec2 push, float most) { return length(min(abs(push) * 0.5, vec2(0.5))) * most; }

// What makes the length of a normal that rows_for_normals turned the one that the wind pushes a cloth by: an object's size when it is the same along all
// axes, else one over the size along the normal. The game has a mark for which it is, and of the places of one model, single or in a list, an
// uneven one marks them all. Where the mark is not known the matrix says. What is squashed flat is pushed along the wind only. marks: an instance's dots.
float cloth_length(vec3 r0, vec3 r1, vec3 r2, uint marks) {
    float volume = abs(dot(r0, cross(r1, r2)));
    if (volume < 1e-12) return 0.0;
    if ((marks & kEven) != 0u) return 1.0;
    if ((marks & kUneven) != 0u) return 1.0 / volume;
    vec3 sizes = r0 * r0 + r1 * r1 + r2 * r2;
    bool even = max(sizes.x, max(sizes.y, sizes.z)) < min(sizes.x, min(sizes.y, sizes.z)) * 1.002;   // the limit is a guess
    return even ? pow(volume, -1.0 / 3.0) : 1.0 / volume;
}

// at: the vertex in the world. r0 to r2: its object's matrix. marks: cloth_length. loose: the mesh's own word on it, 0 to 1. Moves `at`, turns `normal`, and gives
// the colour of a gust that runs over grass.
vec3 own_sway(Air air, uint index, float loose, vec4 r0, vec4 r1, vec4 r2, uint marks, vec4 tangent, inout vec3 at, inout vec3 normal) {
    uint sway = index == kNoMaterial ? kSwayNone : materials[index].sway;
    if (sway == kSwayNone) return vec3(1.0);
    vec4 a = materials[index].extra[0], b = materials[index].extra[1], c = materials[index].extra[2], d = materials[index].extra[3];
    vec3 wind = air.wind.xyz, place = vec3(r0.w, r1.w, r2.w);
    float strength = air.wind.w;
    if (sway == kSwayCloth) {
        float gust = strength * strength * a.x, step = b.x;
        float size = cloth_length(r0.xyz, r1.xyz, r2.xyz, marks);
        vec3 n = normal * size, way = n * a.y + wind * a.z, old = at;
        at += cloth_wave(air, at, way, a, gust, loose);
        if (step > 0.0 && dot(tangent.xyz, tangent.xyz) > 1e-12) {   // the normal, from two points beside it: as far away as the thing is large. Where its
                                                                     // texture is mirrored it points to the other side, in the game too
            vec3 t = tangent.xyz * size, one = old + t * step, two = old + cross(n, t) * (tangent.w * step);
            vec3 turned = cross(one + cloth_wave(air, one, way, a, gust, loose) - old, two + cloth_wave(air, two, way, a, gust, loose) - old);
            if (dot(turned, turned) > 1e-24) normal = turned;
        }
        return vec3(1.0);
    }
    if (sway == kSwayLeaf) {
        // Leaves bow with the wind the more, the higher they are above their object's foot. Each object has its own beat.
        const float kPi = 3.14159265;
        float height = max(at.y - place.y - a.x, 0.0);
        float beat = cos((a.z * air.time - (dot(place, place) * kPi + height * a.y)) * kPi), flutter = sin(b.x * a.z * air.time * kPi);
        float bow = height * strength * b.w * loose * 0.2 * (beat + beat * (1.0 + a.w) + a.w * 2.0);
        at += wind * bow * (vec3(1.0) + flutter * b.yzy);
        vec4 head = push_head(air.before);
        if (head.w > 0.0) {   // the lower a twig, the more it gives way, up to 1.8 m above the foot. It turns round that point
            vec3 push = plant_push(air.before, head.xy, at.xz);
            float above = at.y - push.z, angle = push_angle(push.xy, 0.16 * kPi) * head.w * c.x * sqrt(1.0 - clamp(above / 1.8, 0.0, 1.0));
            if (angle > 0.0) at += vec3(normalize(push.xy) * sin(angle), cos(angle) - 1.0).xzy * above;
        }
        return vec3(1.0);
    }
#ifdef OWN_NO_GRASS
    return vec3(1.0);
#else
    // Grass leans from its foot without getting longer. A gust runs over the ground and colours what it touches.
    vec3 blade = at - place;
    float run = -dot(place.xz, wind.xz);
    float distant = clamp((distance(place, air.eye) - c.z) / max(c.w - c.z, 1e-3), 0.0, 1.0);
    blade *= mix(1.0, d.x, distant);
    vec4 head = push_head(air.before);
    if (head.z > 0.0) {
        vec3 push = plant_push(air.before, head.xy, place.xz);
        float angle = push_angle(push.xy, 0.32 * 3.14159265) * head.z * loose;
        if (angle > 0.0) {
            vec3 axis = vec3(push.y, 0.01, -push.x) * inversesqrt(dot(push.xy, push.xy) + 0.0001);   // the game's two small numbers against a push of nothing
            blade = blade * cos(angle) + cross(axis, blade) * sin(angle) + axis * (dot(axis, blade) * (1.0 - cos(angle)));
        }
    }
    vec3 leaning = blade + vec3(wind.x, 0.0, wind.z) * ((sin(a.w * strength * air.time + run) + b.y) * b.x * 0.1 * loose);
    at = place + (dot(leaning, leaning) > 1e-24 ? normalize(leaning) * length(blade) : leaning);
    float touched = sin(clamp(fract((b.z * strength * air.time + run) * b.w * 0.1) * c.x, 0.0, 1.0) * 3.14159265);
    if (c.y > 0.5) touched = 1.0 - touched;
    return mix(vec3(1.0), a.rgb, touched * 0.7);
#endif
}
