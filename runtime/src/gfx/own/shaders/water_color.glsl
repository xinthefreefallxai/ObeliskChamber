// Water: waves that drift with a current, the ground seen bent through them, a colour that gets deeper with the thickness of the water, a soft
// shore, the sky's reflection and the sun's glint.
#include "frame.glsl"
#include "fog.glsl"
#include "lighting.glsl"
#include "mirror.glsl"
#include "material.glsl"
#include "clear.glsl"
#include "clean.glsl"
layout(set = 3, binding = 6) uniform Fog { FogNumbers fog; };
layout(set = 3, binding = 7) uniform samplerCube fog_place;
#define OWN_FOG_KEPT
#define OWN_FOG fog
#define OWN_FOG_PLACE fog_place
#include "fog.glsl"
layout(location = 0) in vec3 v_world;
layout(location = 1) in vec3 v_normal;
layout(location = 2) in vec2 v_uv;
layout(location = 3) in vec4 v_uv2;
layout(location = 6) in vec4 v_tangent;
layout(location = 0) out vec4 o_color;
const float kPi = 3.14159265;

#include "water_waves.glsl"
#ifdef WATER_REFLECTION
layout(set = 3, binding = 8) uniform sampler2D water_reflection;
#endif
vec3 sky(vec3 d) {
    if (clear.sky[0].w == 0.0) return own_dome(d);    // the ramp has the factor pi in it too
    float row = (1.0 - clamp(abs(d.y), 0.0, 1.0)) * 16.0;
    int i = clamp(int(row), 0, 15);
    return mix(clear.sky[i].rgb, clear.sky[i + 1].rgb, row - float(i));
}
// Gradient noise for the moving light, inspired by Inigo Quilez's Noise - gradient - 2D.
// Our lattice gives each corner two signed slopes from one word. Interpolate the four
// tangent planes with weights whose derivatives vanish on the boundaries.
#include "grain.glsl"
float noise(vec2 at) {
    ivec2 cell = ivec2(floor(at));
    vec2 f = fract(at);
    float sum = 0.0;
    for (int i = 0; i < 4; ++i) {
        ivec2 corner = ivec2(i & 1, i >> 1);
        vec2 delta = f - vec2(corner);
        vec2 weight = 1.0 - smoothstep(0.0, 1.0, abs(delta));
        vec2 gradient = 2.0 * unpackUnorm2x16(grain_bits(cell + corner)) - 1.0;
        sum += weight.x * weight.y * dot(gradient, delta);
    }
    return sum;
}
// The light that waves gather on the ground `down` below the surface: two pictures drift over each other, and noise bends them. The sizes and the
// ways are those of the game's water program.
vec3 light_pattern(Look l, vec3 ground, float down) {
    vec2 at = ground.xz * l.pattern_at.zw;
    float t = clear.time.x, bent = noise(at * 1.28 + t * vec2(0.1886, -0.29816)) * 6.0, level = clamp(down * l.pattern.z, 0.0, 1.0) * 8.0;
    vec3 sum = vec3(0.0);
    if (l.patterns.x != 0u) sum += textureLod(textures[nonuniformEXT(l.patterns.x)], (at * 8.0 + t * vec2(-0.9323, 0.5873) + vec2(bent, 0.0)) * 0.03, level).rgb;
    if (l.patterns.y != 0u) sum += textureLod(textures[nonuniformEXT(l.patterns.y)], (at * 5.6 + t * vec2(0.402, -0.3086) - vec2(0.0, bent)) * 0.03, level).rgb;
    return max(to_working(sum * 1.5), vec3(0.0)) * (clamp((down - l.pattern_at.x) * l.pattern_at.y, 0.0, 1.0) * l.pattern.x);
}
// What comes along `way` from the whole place, or at least from its sky.
vec3 from_far(vec3 way, float roughness) {
    return lighting.mirror.z == 0.0 ? sky(way) : lighting.sun_color.w * around_floor(rooms[16], way, 3.0 * roughness);
}
// The sun on a wave. All waves get the same contrast to the smooth surface, however high the sun stands: ten degrees to both sides of its angle
// tell how much they would have.
float day_on(vec3 n, vec3 flat_normal, Look l) {
    vec3 sun = lighting.sun_direction.xyz;
    if (l.sheen == 0u) return clamp(dot(n, sun), 0.0, 1.0);
    float middle = clamp(dot(flat_normal, sun), 0.0, 1.0), angle = acos(middle);
    vec2 beside = clamp(cos(angle + vec2(0.174533, -0.174533)), 0.0, 1.0);
    float range = max(abs(beside.x - beside.y), max(abs(beside.x - middle), abs(beside.y - middle)));
    return max(clamp(middle + (clamp(dot(n, sun), 0.0, 1.0) - middle) * clamp(l.day.z / max(range, 0.01), 0.0, 5.0), 0.0, 1.0), l.day.y);
}
// 0 for no water, rising to 1. how: factor for the thickness, the share of that when looking along the surface, power
float by_thickness(float thickness, float facing, vec3 how) {
    return 1.0 - pow(1.0 - clamp(thickness * mix(how.y, 1.0, facing) * how.x, 0.0, 1.0), how.z);
}
// The last step gives the whole pixel the fog of the water's distance, and the ground behind it has that of its own in the game. What is this to do with
// the ground before the last step comes? rgb: added to it, a: factor. The colour of the fog hangs on the direction, so both have the same one.
// here: the fog of the water itself, w: the way to it, times: how much farther the ground is.
const vec4 kNoFog = vec4(0.0, 0.0, 0.0, 1.0);
vec4 ground_fog(FogWay w, vec4 here, float times) {
    if (!(times < 1e4)) return kNoFog;                        // the sky keeps the fog of the water's distance, though it has none in the game
    w.way *= times;
    w.far *= times;
    vec4 there = fog_by_distance(kNoFog, w);
    // Behind water that is nearly all fog nothing is seen. The factor can be above 1: where the ground has less fog (it can count from a fixed point),
    // or where the finished fog is brighter.
    return here.a < 0.01 ? kNoFog : vec4(there.rgb - here.rgb, there.a) / here.a;
}
void main() {
    Look l = clear.looks[push.look];
#include "water_normal.glsl"
    float facing = clamp(dot(flat_normal, to_eye), 0.0, 1.0), seen = max(dot(n, to_eye), 1e-4);

    // What lies behind, seen straight and bent. A bent look that meets something in front of the water is not used, and its thickness counts less and
    // less over the last meter before that.
    float here = reach_of(gl_FragCoord.z);
    vec2 straight = gl_FragCoord.xy * frame.screen.zw;
    bool bends = l.kind == 1u;
    // Where a wave leans up in its texture, the look goes up in the picture, whichever way the mesh is turned.
    vec2 bent = !bends ? straight : clamp(straight + vec2(w.x, frame.jitter.w * w.y) * l.refraction, vec2(0.0), clear.depth.zw);
    float thickness = max(behind_reach(straight) - here, 0.0), water = thickness;
    float to_ground = thickness;                       // where the ground's colour is taken
    if (bends) {
        float bent_thickness = behind_reach(bent) - here;
        if (bent_thickness <= 0.0) bent = straight;
        else to_ground = bent_thickness;
        water = clamp(mix(thickness, bent_thickness, l.behind.x * clamp(1.0 + bent_thickness, 0.0, 1.0)), 0.0, 1.0);   // the colour of this kind ends after a meter
    }
    vec3 ground = bends ? textureLod(behind_color, bent, 0.0).rgb : vec3(0.0);   // without waves that bend it the water just lies over the picture, and it is not copied

    float shore = by_thickness(thickness, facing, l.shore);
    // Where there is next to nothing of it, the game does not write its depth. Ours has colour and depth in one, so that last hundredth is not drawn.
    float left = left_near(l.whole, l.fades_near, clear.near_fade.xy, distance(v_world, frame.eye.xyz), gl_FragCoord.x * frame.screen.z);
    if (shore * left < 0.01) {
        o_color = vec4(0.0);
        discard;
        return;
    }
    float cover = shore + (1.0 - shore) * shore * l.shore_more;
    float deep = by_thickness(water, facing, l.depth);
    float much = mix(l.shallow.a, l.deep.a, deep);
    vec3 color = to_working(mix(l.deep.rgb, mix(l.shallow.rgb, l.deep.rgb, deep), much));
    float edge = clamp(49.5 * l.mirror, 0.0, 1.0), mirrored = l.mirror + (edge - l.mirror) * pow(1.0 - min(seen, 1.0), 5.0);
    float solid = mix(l.deep.a, much, much);
    // Where people are in the water, it hides them more or less than the ground. Asked at the pixel itself, not where the waves bend the view to.
    if (push.people != 0u && l.people != 1.0 && texelFetch(people, ivec2(gl_FragCoord.xy), 0).a >= 0.5) solid = pow(max(solid, 1e-6), l.people);
    float amount = mix(mirrored, 1.0, solid);

    vec3 all_around, in_water, way = mirror_way(n, to_eye, l.roughness);
    own_around(v_world, n, way, l.roughness, l.behind.y, true, all_around, in_water);
    if (lighting.mirror.z == 0.0) in_water = sky(way);            // no picture of what is around it: at least the sky
#ifdef WATER_REFLECTION
    // Both mirrors use the waves' roughness. The result holds straight colour and fresh coverage.
    vec4 hit = textureLod(water_reflection, straight * push.height.xy, 5.0 * l.roughness * l.roughness);
    in_water = mix(in_water, hit.rgb, hit.a);
#endif
    // Lamps and rooms do not light the game's water, only the whole place does, and its shadows have a least light instead of a colour.
    // The sky's light comes to the wave itself, or with the sheen to the smooth surface, like the sun's in day_on.
    all_around = own_dome(l.sheen == 0u ? n : flat_normal);
    if (lighting.sun_color.w > 0.0) all_around += lighting.sun_color.w * around_floor(irradiance, n, 0.0);
    // Water is not in the sun's maps, so it needs no step away from itself before it asks them, and the game takes none.
    float visibility = own_visibility(v_world, vec3(0.0)), day = day_on(n, flat_normal, l);
    vec3 sunny = color * max(visibility, l.day.x);
    if (l.pattern.x > 0.01 && visibility > 0.0) {
        vec3 down = (v_world - frame.eye.xyz) * (behind_reach(straight) / here) + frame.eye.xyz;      // the ground, seen straight
        sunny += light_pattern(l, down, v_world.y - down.y) * (kPi * visibility * shore * exp2(-3.32193 * water * l.pattern.y));
    }
    vec3 bounces, light = color * all_around + sunny * lighting.sun_color.rgb * day;
    vec3 mirrored_light = in_water * mirrored_share(vec3(l.mirror), l.roughness, min(seen, 1.0), bounces);
    float kept = 1.0;
    if (l.sheen != 0u) {
        kept = 1.0 - l.day.w * (1.0 - shore * amount);
        float rough = max(0.05 + 0.95 * shore, 0.045);
        vec2 k = mirror_share(rough, facing);
        float share = (l.mirror * k.x + edge * k.y) * (1.0 + l.mirror * (1.0 / max(k.x + k.y, 0.01) - 1.0));
#ifdef WATER_REFLECTION
        vec3 flat_light = mix(from_far(mirror_way(flat_normal, to_eye, rough), rough), hit.rgb, hit.a);
        mirrored_light = 0.5 * (mirrored_light * kept + flat_light * share);
#else
        mirrored_light = 0.5 * (mirrored_light * kept + from_far(mirror_way(flat_normal, to_eye, rough), rough) * share);
#endif
    }
    light = (light + mirrored_light * l.sky_mirror) * lighting.scale.x;
    if (dot(n, lighting.sun_direction.xyz) > 0.0) {
        float strength = 1.0 - pow(1.0 - clamp(mix(1.0, l.glint.x, facing), 0.0, 1.0), l.glint.y);
        if (l.pattern.w > 0.0) strength *= pow(max(shore, 1e-6), l.pattern.w);
        light += lighting.sun_color.rgb * bounces * sun_in(n, to_eye, l.roughness, vec3(l.mirror)) * (strength * kept * visibility * lighting.scale.x);
    }
    light = clean(light);
    // Deep water lets nothing through, and then the fog behind it is not worked out.
    float own = bends ? amount * min(shore / max(cover, 0.01), 1.0) : 1.0, over = bends ? cover * left : amount * shore * left;
    if ((push.fog & 2u) != 0u) over = 1.0;
    bool far_fog = (push.fog & 1u) != 0u, fog_in = far_fog && own < 1.0, fog_behind = far_fog && over < 1.0;
    FogWay to_water;
    vec4 water_fog;
    if (fog_in || fog_behind) {
        vec3 seen_way = v_world - frame.eye.xyz;
        float far = length(seen_way);
        to_water = fog_way(seen_way / far, far);
        water_fog = fog_by_distance(kNoFog, to_water);
    }
    if (bends) {
        if (fog_in) {
            vec4 air = ground_fog(to_water, water_fog, (here + to_ground) / here);
            ground = ground * air.a + air.rgb;
        }
        light = mix(ground, light, own);
    }
    // As it is added to the scene, of which blending keeps 1 - alpha. With the fog that share can be above 1, so the alpha can be below 0.
    o_color = vec4(light * over, over);
    if (fog_behind) {
        vec4 air = ground_fog(to_water, water_fog, (here + thickness) / here);
        o_color = vec4(light * over + air.rgb * (1.0 - over), 1.0 - (1.0 - over) * air.a);
    }
}
