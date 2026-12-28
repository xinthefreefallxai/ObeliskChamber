// A particle over the finished scene. The scene's depth is a texture here, so that a particle can fade where it meets something.
#version 450
#extension GL_GOOGLE_include_directive : require
#include "frame.glsl"
#include "particles.glsl"
#define ON_SCENE (gl_FragCoord.xy * push.to_scene.xy + push.to_scene.zw)   // the later effects have a smaller picture
#define OWN_FEW_SUN_READS
#define OWN_LAMP_SHADOWS
#define OWN_LAMP_POINTS 0.0                                // where the scenery has the soft filter too, as in the game
#include "lighting.glsl"
#include "mirror.glsl"
#define OWN_MIP_BIAS frame.jitter.z
#include "material.glsl"
#include "land_light.glsl"
layout(set = 3, binding = 5) uniform sampler2D u_depth;
layout(std430, set = 3, binding = 6) readonly buffer Measured { float measured; };
layout(set = 3, binding = 8) uniform sampler2D u_behind;   // the scene without particles, for kBend
layout(set = 3, binding = 10) uniform sampler2D u_people;  // Context::surface_image, for kNotPeople
#include "fog.glsl"
layout(set = 3, binding = 11) uniform Fog { FogNumbers fog; };   // zeros: none
#define OWN_FOG fog
#define OWN_FOG_PLACE irradiance                           // the light of the place, which is what the fog's colours come from too (Context::fog_place)
#include "fog.glsl"
layout(location = 0) flat in vec4 v_color0;
layout(location = 1) flat in vec4 v_color1;
layout(location = 2) in vec4 v_uv01;
layout(location = 3) in vec4 v_uv2;
layout(location = 4) in vec3 v_world;
layout(location = 5) in vec3 v_normal;
layout(location = 5, component = 3) in float v_sun;
layout(location = 6) in vec4 v_mesh_color;
layout(location = 7) flat in uint v_look;
layout(location = 8) in vec4 v_tangent;
layout(location = 9) in float v_fade;
layout(location = 10) in float v_round;
layout(location = 11) in vec4 v_next;
layout(location = 12) flat in vec4 v_near;
layout(location = 13) flat in vec4 v_went;
layout(location = 14) flat in vec4 v_up;
layout(location = 0, index = 1) out vec4 o_cover;   // with kRuns: o_color.a goes to the scene's alpha, and this says how much is covered
#include "running.glsl"
layout(location = 0, index = 0) out vec4 o_color;   // added to what is there. Alpha: how much of that is covered. kMultiply: a factor for it
#define LOOK looks[v_look]
layout(constant_id = 1) const bool plain = false;   // it only shines by itself: no light falls on it, it has no normals and bends nothing

layout(constant_id = 3) const bool tells = false;   // it is drawn into the picture of the motion instead, those with kTellsMotion
#include "motion_out.glsl"
#include "particle_color.glsl"
#include "clean.glsl"

// One of its textures. Of three pictures in one it shows what belongs to its distance.
vec4 shown(uint k, vec2 uv) {
    if (plain || (LOOK.flags & kFocusPick) == 0u && (LOOK.more & (kLevelPick | kPatternFlow)) == 0u) return picture(k, uv);
    uint number = LOOK.picture[k].number;
    float c = min(8.0 * abs(clamp((1.0 - push.focus.y * gl_FragCoord.w) * push.focus.x, -1.0, 1.0)), 1.0);
    vec4 t;
    if ((LOOK.more & kLevelPick) != 0u) {
        t = textureLod(textures[nonuniformEXT(number)], uv, (1.0 - c) * float(textureQueryLevels(textures[nonuniformEXT(number)])));
    } else if ((LOOK.more & kPatternFlow) != 0u && k == 0u) {
        uint flow = LOOK.picture[2].number;
        vec2 from = own_texture(flow, v_uv2.xy).xy, to = own_texture(flow, v_next.zw).xy;
        t = mix(own_texture(number, uv - from * LOOK.flow * v_near.w), own_texture(number, v_next.xy + to * LOOK.flow * (1.0 - v_near.w)), v_near.w);
    } else {
        t = own_texture(number, uv);
    }
    if ((LOOK.flags & kFocusPick) != 0u) t.rgb = vec3(mix(mix(t.r, t.g, min(2.0 * c, 1.0)), t.b, max(2.0 * c - 1.0, 0.0)));
    if ((LOOK.picture[k].flags & kSquare) != 0u) t.rgb *= t.rgb;
    return t;
}
// The picture behind, moved by texture 0 and as strongly as `weight` says, as the game shows it.
vec3 behind(vec2 way, float weight, float exposure) {
    vec2 shift = (2.0 * way - 1.0) * v_uv2.w * vec2(LOOK.distort[0], LOOK.distort[1]) * weight;
    if ((LOOK.flags & kBendScreen) == 0u) shift *= 25.0 * gl_FragCoord.w;   // as far in the world wherever it is
    vec2 uv = gl_FragCoord.xy * push.to_scene.xy + push.to_scene.zw + vec2(shift.x, -frame.jitter.w * shift.y), edge = 0.5 * frame.screen.zw;
    vec3 c = min(textureLod(u_behind, clamp(uv, edge, vec2(push.to_stored[0].w, push.to_stored[1].w) - edge), 0.0).rgb * exposure, 65000.0);
    c.r = dot(push.to_stored[0].xyz, c);           // one after the other, as in turned
    c.g = dot(push.to_stored[1].xyz, c);
    c.b = dot(push.to_stored[2].xyz, c);
    return max(c, 0.0);
}
// Lamps that shine through from behind (all kinds but the rectangle, as in the game): the more, the nearer the way to the eye is to the light's own way.
// How far a normal bends that way, and how narrow it is, belongs to the scene. No shadow, not even that of people. The lamps are found as in local_light.
vec3 lamps_through(vec3 world, vec3 n, vec3 to_eye) {
    uint words = uint(lighting.sun_direction.w);
    if (words == 0u) return vec3(0.0);
    uvec2 tile = min(uvec2(ON_SCENE * vec2(32, 18)), uvec2(31, 17));
    uint depth = uint(min(0.5 / gl_FragCoord.w, 31.0));
    vec3 sum = vec3(0.0);
    for (uint i = 0u; i < words; ++i) {
        uint bits = grid.mask[tile.x][i] & grid.mask[32u + tile.y][i] & grid.mask[50u + depth][i];
        while (bits != 0u) {
            Lamp light = grid.lights[32u * i + uint(findLSB(bits))];
            bits &= bits - 1u;
            if (light.kind == 3u) continue;
            light.color.rgb *= light.gains.x * light.gains.z;   // the soft light of the world, as in lamp_light
            if (light.relative > 0.0) light.color.rgb *= relative_gain(light.relative);
            vec3 L = -light.axis.xyz;
            float amount;
            if (light.kind == 4u) {
                vec4 p = vec4(world, 1.0);
                vec3 q = vec3(dot(light.box[0], p), dot(light.box[1], p), dot(light.box[2], p));
                vec3 f = smoothstep(vec3(0.0), max(light.edge.xyz, vec3(1e-5)), 1.0 - vec3(abs(q.xy), -q.z) / vec3(light.tangent.w, light.edge.w, light.center.w));
                amount = q.z <= 0.0 ? f.x * f.y * f.z : 0.0;
            } else {
                vec3 ray = light.center.xyz - world;
                float d2 = dot(ray, ray), radius2 = light.center.w * light.center.w;
                if (d2 >= radius2 || d2 < 1e-12) continue;
                L = ray * inversesqrt(d2);
                float q = d2 / radius2, window = clamp(light.cone.y - dot(L, light.axis.xyz) * light.cone.x, 0.0, 1.0) * (1.0 - q * q);
                amount = window * window / max(0.25, light.axis.w + d2 * light.color.w * light.color.w);
            }
            vec3 through = n * lighting.through.w - L;
            float towards = clamp(dot(through, to_eye) / max(length(through), 1e-6), 0.0, 1.0);
            if (towards > 0.0) sum += light.color.rgb * (amount * pow(towards, lighting.through_power.x));
        }
    }
    return sum;
}
// The light that one with this colour gives off, before the exposure. n: its normal with all bumps. to_eye: of length 1.
vec3 reflected(vec3 color, vec3 n, vec3 to_eye) {
    vec3 sun = lighting.sun_direction.xyz, through = n * LOOK.through_bend - sun;
    bool shaded = (LOOK.more & kSunShadow) != 0u;
    float cosine = (LOOK.more & kEvenSun) != 0u ? 1.0 : clamp(dot(n, sun), 0.0, 1.0), visibility = 1.0;
    float towards = LOOK.through > 0.0 ? clamp(dot(through, to_eye) / max(length(through), 1e-6), 0.0, 1.0) : 0.0;   // smoke and leaves in front of the sun
    float land = (LOOK.more & kOnLand) != 0u ? land_share(v_world) : 0.0;
    if (shaded && LOOK.shadow > 0.0 && (cosine > 0.0 || towards > 0.0 || land > 0.0)) {
        visibility = (LOOK.more & kShadowTwice) != 0u ? v_sun * v_sun : own_visibility(v_world, n);
        visibility = mix(1.0, visibility, LOOK.shadow);
    }
    float direct = cosine * visibility;
    vec3 light = vec3(direct);
    if (shaded) {                                  // as in own_light
        float shade = (1.0 - direct) * (1.0 - min(visibility, cosine / lighting.tint.w)), gain = lighting.sky_color.w;
        vec3 tint = lighting.tint.rgb;
        if (shade > 0.0 && lighting.eye.w > 0.0) {
            float t = pow(clamp((distance(v_world, lighting.eye.xyz) - lighting.distant.w) * lighting.eye.w, 0.0, 1.0), lighting.scale.w);
            tint = mix(tint, lighting.distant.rgb, t);
            gain = mix(gain, lighting.ground_color.w, t);
        }
        light += shade * gain * tint;
    }
    if (towards > 0.0) light += LOOK.through * visibility * pow(towards, LOOK.through_power);
    light *= lighting.sun_color.rgb;
    if ((LOOK.more & kLamps) != 0u) {
        light += local_light(v_world, n);
        if (LOOK.through > 0.0) light += LOOK.through * lamps_through(v_world, n, to_eye);
    }

    bool mirrors = (LOOK.more & kMirrorsAround) != 0u;
    vec3 way = mirror_way(n, to_eye, LOOK.roughness), around, mirrored;
    if ((LOOK.more & kRooms) != 0u) {
        own_around(v_world, n, way, LOOK.roughness, 0.5, mirrors, around, mirrored);
    } else {                                       // as own_around where there are no rooms
        around = own_dome(n);
        mirrored = own_dome(way);
        if (lighting.sun_color.w > 0.0) {
            around += lighting.sun_color.w * around_floor(irradiance, n, 0.0);
            if (mirrors && lighting.mirror.z > 0.0) mirrored = lighting.sun_color.w * around_floor(rooms[16], way, 3.0 * LOOK.roughness);
            else if (mirrors) mirrored += lighting.sun_color.w * textureLod(irradiance, vec3(way.xy, -way.z), 0.0).rgb;
        }
    }
    // An even sun's does not take the light of the sky and the ground, where the world around it is known.
    if ((LOOK.more & kEvenSun) != 0u && lighting.sun_color.w > 0.0) around = max(around - own_dome(n), 0.0);
    vec3 sum = color * (1.0 - LOOK.metal) * (light + around);
    if ((LOOK.more & (kMirrorsSun | kMirrorsAround)) != 0u) {
        vec3 straight = 0.04 + (color - 0.04) * LOOK.metal, bounces;
        vec3 share = mirrored_share(straight, LOOK.roughness, max(dot(n, to_eye), 1e-5), bounces);
        if (mirrors) sum += share * mirrored;
        if ((LOOK.more & kMirrorsSun) != 0u) sum += lighting.sun_color.rgb * sun_in(n, to_eye, LOOK.roughness, straight) * bounces * visibility;
    }
    sum *= lighting.scale.x;
    return land > 0.0 ? mix(sum, land_effect(v_world, color, n, visibility), land) : sum;
}
void main() {
    // The particle's own textures are read before anything is left out: they need the neighbouring pixels.
    uint pictures = LOOK.pictures;
    vec4 t = vec4(1.0);
    vec2 uv1 = v_uv01.zw, slides = vec2(0.0);
    if (kRuns && v_went.w != 0.0) for (uint k = 0u; k < 3u; ++k) {   // the same for all of a particle. The derivatives are taken before anything is left out
        vec2 uv = k == 0u ? v_uv01.xy : k == 1u ? v_uv01.zw : v_uv2.xy, way = slid(v_went.w * LOOK.picture[k].shift_speed, dFdx(uv), dFdy(uv));
        if ((pictures >> k & 1u) != 0u && dot(way, way) > dot(slides, slides)) slides = way;
    }
    bool distort = (LOOK.flags & kDistort) != 0u, bends = !plain && (LOOK.flags & kBend) != 0u;
    bool flows = !plain && (LOOK.more & kFlow) != 0u;
    if ((pictures & 1u) != 0u && !flows) {
        t = shown(0u, v_uv01.xy);
        t = vec4(color_input(0u, t), alpha_input(0u, t));
        if (distort) {                             // it moves texture 1. Where there is none, it is shown itself, still from -1 to 1
            t = t * 2.0 - 1.0;
            if ((pictures & 2u) != 0u) {
                uv1 += v_uv2.w * vec2(LOOK.distort[0], LOOK.distort[1]) * t.xw;
                t = vec4(1.0);
            }
        }
    } else if (distort && (pictures & 2u) == 0u) {
        t.rgb = vec3(0.5);                         // nothing to move and nothing to move it by: the game's is a grey then
    }
    // Two copies of the pictures slide along. While one goes back to where it began, only the other is seen.
    vec4 slide = vec4(0.0);
    float second_share = 0.0;
    if (flows) {
        vec2 way = (2.0 * own_texture(LOOK.picture[2].number, v_uv2.xy).xy - 1.0) * vec2(-LOOK.flow, LOOK.flow);
        vec2 at = fract(push.time * 0.01 * LOOK.flow_speed + vec2(0.5, 0.0));
        slide = vec4(at.x * way, at.y * way);
        float x = at.x < 0.5 ? 2.0 * at.x : 2.0 - 2.0 * at.x;
        second_share = x < 0.5 ? 1.0 - 0.5 * pow(2.0 * x, LOOK.flow_shape) : 0.5 * pow(2.0 - 2.0 * x, LOOK.flow_shape);
        uint number = LOOK.picture[0].number;
        t = vec4(mix(own_texture(number, v_uv01.xy + slide.xy).rgb, own_texture(number, v_uv01.xy + slide.zw).rgb, second_share), own_texture(number, v_uv2.xy).a);
    }
    vec3 bend = vec3(0.0, 0.0, 1.0);
    float normals_alpha = 1.0;                     // a texture of normals has an alpha too, which only kBendAll looks at
    bool last_bends = !plain && distort && (LOOK.flags & kLit) != 0u && (LOOK.flags & kNormalMap) != 0u;   // texture 1 is the one that is moved, and has the colours
    uint of_normals = last_bends ? 2u : 1u;
    if (!plain && (pictures & (1u << of_normals)) != 0u && (LOOK.flags & (kNormalMap | kLamp)) != 0u) {
        vec4 normals = own_texture(LOOK.picture[of_normals].number, last_bends ? v_uv2.xy : v_uv01.zw + slide.xy);
        if (flows) normals = vec4(mix(normals.xy, own_texture(LOOK.picture[1].number, v_uv01.zw + slide.zw).xy, second_share) * LOOK.flow_normal, 0.0, 1.0);
        bend.xy = normals.xy;                      // textures of normals are stored from -1 to 1. With last_bends it is an ordinary picture, from 0 to 1: the game takes it as it is, too
        normals_alpha = alpha_input(1u, normals);
        bend.z = sqrt(clamp(1.0 - dot(bend.xy, bend.xy), 0.0, 1.0));
    }
    vec4 second = vec4(1.0), third = vec4(1.0);
    bool has_second = (pictures & 2u) != 0u && (plain || (LOOK.flags & kNormalMap) == 0u || last_bends), has_third = (pictures & 4u) != 0u && !last_bends && (plain || (LOOK.more & (kFlow | kPatternFlow)) == 0u);
    if (flows) {
        if (has_second) t.a *= own_texture(LOOK.picture[1].number, uv1).a;
        has_second = false;
    }
    if (has_second) {
        second = shown(1u, uv1);
        second = vec4(color_input(1u, second), alpha_input(1u, second));
    }
    if (has_third) {
        third = shown(2u, v_uv2.xy);
        third = vec4(color_input(2u, third), alpha_input(2u, third));
    }
    float exposure = push.effect_color.w > 0.0 ? push.effect_color.w : measured;
    if (bends) {
        vec4 way = (pictures & 1u) != 0u ? t : vec4(0.505, 0.505, 0.0, 1.0);
        if ((pictures & 2u) != 0u && (LOOK.flags & kBendAll) != 0u) way.w = joined(way, vec4(vec3(1.0), has_second ? second.a : normals_alpha), 0u).w;
        if (has_third && (LOOK.flags & kBendAll) != 0u) way.w = joined(way, third, 1u).w;
        t = vec4(LOOK.color_from != 0u ? behind(way.xy, way.w, exposure) : vec3(1.0), 1.0);
        if (has_second) t = vec4(joined(t, second, 0u).rgb, second.a);
        if (has_third) t = vec4(joined(t, third, 1u).rgb, has_second ? joined(t, third, 1u).a : third.a);
    } else {
        if (has_second) t = distort || (pictures & 1u) == 0u ? second : joined(t, second, 0u);
        if (has_third) t = joined(t, third, 1u);
    }
    if (!flows) t.a = joined(t, v_mesh_color, 2u).a;

    // What hides it.
    if (bends && LOOK.color_from != 0u && push.to_stored[2].w == 0.0) discard;
    vec2 place = ON_SCENE;
    if ((LOOK.more & kNotPeople) != 0u && (push.people & 1u) != 0u && texelFetch(u_people, ivec2(place * vec2(textureSize(u_people, 0))), 0).a >= 0.5) discard;
    if (LOOK.side != 0u && (gl_FrontFacing == (frame.jitter.w < 0.0)) != (LOOK.side == 1u)) discard;

    vec3 color = color_of(t.rgb, (LOOK.more & kSecondColor) != 0u ? v_color1.rgb : v_color0.rgb, v_color1.rgb, v_mesh_color.rgb);
    float alpha = alpha_of(t.a, v_color0.a, v_color1.a);
    vec3 to_eye = frame.eye.xyz - v_world;
    float far = length(to_eye);
    float depth = 0.0;                             // of what stands there
    if (kRuns || (LOOK.flags & (kSoft | kFlat)) != 0u) depth = texelFetch(u_depth, ivec2(place * vec2(textureSize(u_depth, 0))), 0).r;
    if ((LOOK.flags & (kSoft | kFlat)) != 0u) {
        float scene = depth > push.up.w ? push.right.w / (depth - push.up.w) : 1e9;   // nothing is there: far away
        if ((LOOK.flags & kSoft) != 0u) alpha *= clamp(((LOOK.more & kThroughWalls) != 0u ? v_uv2.z - scene : scene - v_uv2.z) / max(LOOK.soft, 1e-6), 0.0, 1.0);
        if ((LOOK.flags & kFlat) != 0u && !(abs(scene - v_uv2.z) < LOOK.gap)) alpha = 0.0;
    }
    if ((LOOK.flags & kAngleFade) != 0u) {
        float seen = within(abs(dot(v_normal, to_eye)) / max(far, 1e-12), LOOK.angle_fade[0], LOOK.angle_fade[1]);
        alpha *= seen * seen * (3.0 - 2.0 * seen);
    }
    alpha *= v_fade;
    if (v_near.x > 0.0) {                          // as left_near, but by the fourth power
        float x = place.x * 2.0 - 1.0;
        vec2 range = v_near.yz * (1.0 - 0.5 * min(x * x, 1.0));
        float there = clamp((far - range.y) / (range.x - range.y), 0.0, 1.0);
        there *= there;
        alpha *= 1.0 + (there * there - 1.0) * v_near.x;
    }
    bool by_alpha = LOOK.blend < kScreen;          // the others give their colour whole
    bool whole = (LOOK.flags & kSolid) != 0u && LOOK.alpha_test == 7u;   // nothing asks for its alpha
    if (!passes(LOOK.alpha_test, alpha, LOOK.alpha_limit) || (by_alpha && !whole && !(alpha > 0.0))) discard;
    if (tells) {                                   // where something of it is seen. It goes along with its emitter, whatever it does by itself
        float there = texelFetch(u_depth, ivec2(gl_FragCoord.xy), 0).r;
        uint is = gl_FragCoord.z > there ? 1u : gl_FragCoord.z == there ? 2u : 4u;   // nearer, the same, farther, as ParticleTest adds them up
        if (!(alpha > 0.0) || (push.people >> 1 & is) == 0u) discard;
        vec4 now = to_clip(v_world), before = vec4(v_world - v_went.xyz, 1.0);
        o_color = vec4(motion_of(now.xy / now.w - frame.jitter.xy, vec3(dot(frame.previous[0], before), dot(frame.previous[1], before), dot(frame.previous[3], before))), 0.0, 0.0);
        return;
    }

    if ((LOOK.flags & kSolid) != 0u) alpha = 1.0;
    if ((LOOK.flags & kEffectColor) != 0u) color *= push.effect_color.rgb;
    vec3 n = vec3(0.0, 1.0, 0.0);
    if (!plain) {
        // Its own normal, on both sides. It does not turn to who looks at it.
        vec3 smooth_normal = dot(v_normal, v_normal) > 1e-12 ? normalize(v_normal) : n;
        n = (LOOK.flags & kLampFixed) != 0u ? normalize(bend + vec3(0.0, 0.0, 1e-6)) :
            v_up.w != 0.0 ? normalize(smooth_normal * (bend.z + 1e-6) + v_tangent.xyz * bend.x + v_up.xyz * bend.y) : bent_normal(smooth_normal, v_tangent, bend);
        if ((LOOK.flags & kTwoTone) != 0u) color *= mix(vec3(LOOK.low[0], LOOK.low[1], LOOK.low[2]), vec3(LOOK.tint[0], LOOK.tint[1], LOOK.tint[2]), 0.5 + 0.5 * n.y);
        if ((LOOK.flags & kLamp) != 0u) color *= clamp(dot(n, (LOOK.flags & kLampFixed) != 0u ? vec3(0.0, 0.7071068, 0.7071068) : normalize(vec3(0.0, 100.0, 100.0) - v_world)), 0.3, 1.0);
        if ((LOOK.flags & kLit) != 0u) color *= vec3(LOOK.tint[0], LOOK.tint[1], LOOK.tint[2]);
    }
    color *= v_round;
    if ((LOOK.flags & kSceneColors) == 0u) color = turned(color);
    if (LOOK.blend == kMultiply) {
        o_color = vec4(max(clean(color), 0.0), 1.0);
        return;
    }
    if (!plain && (LOOK.flags & kLit) != 0u) {
        color = reflected(color, n, to_eye / max(far, 1e-12));
        if ((LOOK.more & kFog) != 0u) color = fogged_lit_at(color, -to_eye);   // the scene's own was laid before, only over what is solid
    } else {                                      // the game gives it as it is shown
        color = exposure > 0.0 ? color / exposure : vec3(0.0);
    }
    if (by_alpha) color *= alpha;
    // By day what shines comes close to the largest number a picture can hold, for it is divided by the exposure. More than that keeps its hue: with each
    // channel stopped by itself orange sparks turn yellow.
    color = clamp(mix(color, vec3(0.0), isnan(color)), (LOOK.more & kTakesLight) != 0u ? -1e30 : 0.0, 1e30);
    float most = max(abs(color.r), max(abs(color.g), abs(color.b)));
    if (most > kBrightest) color *= kBrightest / most;
    // kScreen covers each channel by as much as is shown of it. The three together are near enough.
    o_color = vec4(color, LOOK.blend == kScreen ? dot(clamp(color * exposure, 0.0, 1.0), vec3(1.0 / 3.0)) : LOOK.blend == kAdd ? 0.0 : alpha);
    if (kRuns) {
        o_cover = vec4(o_color.a);
        if ((LOOK.more & kTellsMotion) == 0u) o_color.a += 1024.0 * min(abs(exposure * dot(o_color.rgb, vec3(0.25, 0.5, 0.25))), kMostRuns) * runs(v_world, v_went, slides, depth);
    }
}
