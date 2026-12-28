// How a particle looks at its age: what the shaders of particles and of marks on surfaces share. ParticleLook in nxrt/own_particles.h says what the
// values mean. particles.glsl has the rest of the particles' own.
struct Picture {
    uint number, flags, patterns;
    float period;
    int order[32];
    vec2 shift_speed, shift;
    vec2 shift_random, scale_speed;
    vec2 scale, scale_random;
    float turn_speed, turn, turn_random, spread;
    vec2 size, cells;
};
struct Look {
    vec4 curves[48];        // eight keys each: color 0, color 1, alpha 0, alpha 1, size, param
    uint keys[8];
    float repeat[8], repeat_random[8];
    Picture picture[3];
    uint flags, blend, facing, turn, test, side, pictures, alpha_test;
    uint color_from, alpha_from, color_mix[3], alpha_mix[3], color_input[3], alpha_input[3];
    uint wave;
    float wave_amount, wave_period, wave_phase, wave_random;
    float alpha_limit, offset, centre[2], color_scale, distort[2], soft, angle_fade[2], near_fade[2], far_fade[2], turn_drag;
    float turn_random[3], through, turn_speed[3], through_power, turn_speed_random[3], through_bend, tint[3], stretch, size_at[2], corner_soft[2], gap, low[3], near_side;
    uint more;
    float shadow, metal, roughness, flow, flow_speed, flow_normal, flow_shape;
    uint by_chance;
    float wave_high[4];
    float near_from;
    uint shape_color, shape_alpha;
    float depth, cut[4];
};
layout(std430, set = 3, binding = 0) readonly buffer Looks { Look looks[]; };

const uint kFit = 1u, kClamp = 2u, kLoop = 4u, kRandom = 8u, kRandomStart = 16u, kFlipX = 32u, kFlipY = 64u, kSquare = 128u, kOnShape = 256u, kMirrored = 512u, kBySizeX = 1024u, kBySizeY = 2048u;
const uint kLit = 1u, kEffectColor = 2u, kSoft = 4u, kAngleFade = 8u, kNearFade = 16u, kFarFade = 32u, kWaveAlpha = 64u, kWaveSize = 128u,
           kFlipTurnX = 256u, kFlipTurnY = 512u, kFlipTurnZ = 1024u, kDistort = 2048u, kSameRandom = 4096u, kTowardsCamera = 8192u, kSolid = 16384u, kNormalMap = 32768u,
           kBend = 65536u, kBendAll = 131072u, kBendScreen = 262144u, kCornerAngleFade = 524288u, kCornerSoft = 1048576u, kSameSize = 2097152u,
           kSmallNear = 4194304u, kLargeFar = 8388608u, kFlat = 16777216u, kLamp = 33554432u, kLampFixed = 67108864u, kTwoTone = 134217728u, kFocusPick = 268435456u,
           kNearSide = 536870912u, kSceneColors = 1073741824u;
const uint kSunShadow = 1u, kShadowTwice = 2u, kRooms = 4u, kLamps = 8u, kMirrorsSun = 16u, kMirrorsAround = 32u, kRound = 64u, kLevelPick = 128u,
           kFlow = 256u, kPatternFlow = 512u, kSunFlare = 1024u, kMoonFlare = 2048u, kThroughWalls = 4096u, kSecondColor = 8192u, kNotPeople = 16384u, kEvenSun = 32768u, kFog = 65536u, kOnLand = 131072u,
           kOwnDepth = 262144u, kSeenFarther = 524288u, kOffsetBySize = 1048576u, kTakesLight = 2097152u, kTellsMotion = 4194304u;   // of `more`
const uint kOver = 0u, kAdd = 1u, kSubtract = 2u, kScreen = 3u, kMultiply = 4u, kWhole = 5u;
const float kTau = 6.28318531;
#define LOOK looks[l]

float within(float x, float from, float to) { return clamp((x - from) / (abs(to - from) > 1e-6 ? to - from : 1e-6), 0.0, 1.0); }

vec3 curve(uint l, uint which, float age, float life, float random) {
    uint keys = min(LOOK.keys[which], 8u), at = which * 8u;
    if (keys == 0u) return vec3(1.0);
    if ((LOOK.by_chance >> which & 1u) != 0u) return LOOK.curves[at + uint(clamp(int(random * float(keys)), 0, int(keys) - 1))].xyz;
    float repeat = LOOK.repeat[which];
    float t = repeat > 0.0 ? fract(age / repeat + random * LOOK.repeat_random[which]) : age / max(life, 1e-6);
    if (t <= LOOK.curves[at].w) return LOOK.curves[at].xyz;
    for (uint i = 1u; i < keys; ++i) {
        vec4 a = LOOK.curves[at + i - 1u], b = LOOK.curves[at + i];
        if (t < b.w) return mix(a.xyz, b.xyz, (t - a.w) / max(b.w - a.w, 1e-6));
    }
    return LOOK.curves[at + keys - 1u].xyz;
}

int cell(uint l, uint k, float age, float life, float random) {
    uint flags = LOOK.picture[k].flags;
    int n = int(min(LOOK.picture[k].patterns, 32u));
    if (n == 0) return 0;
    int now = int(age / max(LOOK.picture[k].period, 1e-3)), any = int(fract(random * LOOK.picture[k].spread) * float(n)), i = 0;
    if ((flags & kFit) != 0u) i = int(age * float(n) / max(life, 1e-6));
    else if ((flags & kClamp) != 0u) i = min(now, n - 1);
    else if ((flags & kLoop) != 0u) i = now + ((flags & kRandomStart) != 0u ? any : 0);
    else if ((flags & kRandom) != 0u) i = any;
    return LOOK.picture[k].order[max(i, 0) % n];
}

// Where texture k is read. uv: the shape's own. edge: a flipped picture is read at edge - uv. next: in the cell after the one it shows, which is at
// most as many as texture 0 has
vec2 picture_uv(uint l, uint k, vec2 uv, float age, float life, vec4 random, float edge, bool next) {
    uint flags = LOOK.picture[k].flags;
    vec2 flip = k == 0u ? random.xy : k == 1u ? random.zw : random.yz;
    if ((flags & kFlipX) != 0u && flip.x > 0.5) uv.x = edge - uv.x;
    if ((flags & kFlipY) != 0u && flip.y > 0.5) uv.y = edge - uv.y;
    vec3 r = k == 0u || (LOOK.flags & kSameRandom) != 0u ? random.xyz : k == 1u ? random.yzx : random.zxy;
    vec2 scale = LOOK.picture[k].scale + (1.0 + (k == 2u ? random.xy : r.xy)) * LOOK.picture[k].scale_random + age * LOOK.picture[k].scale_speed;
    vec2 cells = max(LOOK.picture[k].cells, vec2(1.0)), size = LOOK.picture[k].size / cells;
    int i = cell(l, k, age, life, r.x), across = int(cells.x);
    if (next) i = min(i + 1, int(LOOK.picture[0].patterns));
    vec2 shift = age * LOOK.picture[k].shift_speed + LOOK.picture[k].shift - (2.0 * r.xy - 1.0) * LOOK.picture[k].shift_random;
    // On a plain square or a band both the turn and the scale are about its middle, before its texture is laid on it. On any other shape they are about the
    // texture's, and the same number turns it the other way.
    bool shape = (flags & kOnShape) != 0u;
    float a = age * LOOK.picture[k].turn_speed + (r.z + 1.0) * LOOK.picture[k].turn_random + LOOK.picture[k].turn;
    if (!shape) a = -a;
    vec2 p = shape ? size * uv - 0.5 : uv - 0.5;
    p = vec2(cos(a) * p.x + sin(a) * p.y, cos(a) * p.y - sin(a) * p.x);
    return (shape ? scale * p + 0.5 : size * (p + 0.5) + (scale - 1.0) * p) + size * vec2(i % across, i / across) - shift;
}
vec2 picture_uv(uint l, uint k, vec2 uv, float age, float life, vec4 random, float edge) { return picture_uv(l, k, uv, age, life, random, edge, false); }
vec2 picture_uv(uint l, uint k, vec2 uv, float age, float life, vec4 random) { return picture_uv(l, k, uv, age, life, random, 1.0); }

float wave_of(uint l, float x, float amount) {
    float f = fract(x);
    float part = LOOK.wave == 1u ? cos(kTau * x) * 0.5 + 0.5 : LOOK.wave == 2u ? f : LOOK.wave == 3u ? float(f < 0.5) : 0.0;
    return abs(1.0 - part * amount);
}
float wave(uint l, float age, float random) { return wave_of(l, random * LOOK.wave_random + (age + LOOK.wave_phase) / max(LOOK.wave_period, 1e-3), LOOK.wave_amount); }
float high_wave(uint l, float age, float random) {
    return wave_of(l, random * LOOK.wave_high[3] + (age + LOOK.wave_high[2]) / max(LOOK.wave_high[1], 1e-3), LOOK.wave_high[0]);
}

vec3 turn_about(vec3 p, uint axis, float a) {   // 0: x, 1: y, 2: z
    float c = cos(a), s = sin(a);
    if (axis == 0u) return vec3(p.x, c * p.y - s * p.z, s * p.y + c * p.z);
    if (axis == 1u) return vec3(c * p.x + s * p.z, p.y, c * p.z - s * p.x);
    return vec3(c * p.x - s * p.y, s * p.x + c * p.y, p.z);
}
vec3 turned(vec3 p, uint kind, vec3 a) {
    if (kind >= 1u && kind <= 3u) return turn_about(p, kind - 1u, a[kind - 1u]);
    if (kind == 4u) return turn_about(turn_about(turn_about(p, 1u, a.y), 2u, a.z), 0u, a.x);
    if (kind == 5u) return turn_about(turn_about(turn_about(p, 0u, a.x), 1u, a.y), 2u, a.z);
    if (kind == 6u) return turn_about(turn_about(turn_about(p, 2u, a.z), 0u, a.x), 1u, a.y);
    return p;
}
// How far a particle has turned around each axis at its age. start: as it was born. A turn drag of 1: nothing slows it. 0: it turns once by its speed.
vec3 turn_angles(uint l, float age, vec3 random, vec3 start) {
    float drag = LOOK.turn_drag, left = drag == 0.0 ? (age > 0.0 ? 0.0 : 1.0) : pow(abs(drag), age), way = drag == 1.0 ? age : (1.0 - left) / (1.0 - drag);
    vec3 other = random.yzx, sum = random + other - 1.0;
    vec3 side = mix(vec3(1.0), vec3(-1.0), bvec3((LOOK.flags & kFlipTurnX) != 0u && other.x > 0.5, (LOOK.flags & kFlipTurnY) != 0u && other.y > 0.5,
                                                 (LOOK.flags & kFlipTurnZ) != 0u && other.z > 0.5));
    return side * start + (random - 0.5) * vec3(LOOK.turn_random[0], LOOK.turn_random[1], LOOK.turn_random[2]) +
           side * way * (vec3(LOOK.turn_speed[0], LOOK.turn_speed[1], LOOK.turn_speed[2]) +
                         sum * vec3(LOOK.turn_speed_random[0], LOOK.turn_speed_random[1], LOOK.turn_speed_random[2]));
}
#undef LOOK
