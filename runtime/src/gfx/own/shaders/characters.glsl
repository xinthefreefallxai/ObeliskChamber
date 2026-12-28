#include "frame.glsl"
layout(location = 4) flat in uvec4 v_surface;
// A line round a figure is drawn by a pipeline of its own, so each program holds the light of one of the two only.
layout(constant_id = 4) const uint kFigure = 0u;     // 1: this one draws no lines, 2: nothing else, 0: whatever comes, more: only common bodies of one kind, 2 more than it
// Common bodies have none of the looks that few have, and are in a place without the light that few have (CharactersPart::common says which). What kCommon
// leaves out is then not even in the program: it would take the card room for each point of everybody.
const bool kCommon = kFigure > 2u, kOneLayer = kCommon;
#define OWN_LOOKS
uint kind_of() { return kCommon ? kFigure - 2u : v_surface.z; }
bool is_plain() { return !kCommon && v_surface.z == 0u; }     // no known part of a person: what bends in the scenery, or a missing material
bool is_line() { return kFigure == 2u || (kFigure == 0u && (v_surface.w & 4u) != 0u); }
// Only figures with temporal reconstruction get an extra level of detail.
// The same lookup also feeds the alpha test, but ramps have their own LOD.
#define OWN_MIP_BIAS (frame.jitter.z - float((v_surface.w & 64u) != 0u))
#define OWN_FIGURE_SHADOW
#ifndef OWN_NO_TEXTURES
#define OWN_LAMP_SHADOWS
#endif
#include "lighting.glsl"
#include "material.glsl"
#include "scenery_light.glsl"
#include "ground_marks.glsl"
#include "capsules.glsl"
#include "characters_alpha.glsl"
#include "scenery_look.glsl"
#define CHARACTER_SET 3
#include "characters_extras.glsl"
#include "clean.glsl"
#ifndef OWN_NO_TEXTURES
layout(set = 3, binding = 2) uniform sampler3D costume_ramps[];
#endif
layout(location = 0) in vec3 v_world;
layout(location = 1) in vec3 v_normal;
layout(location = 2) in vec2 v_uv;
layout(location = 3) in vec4 v_uv2;
layout(location = 5) flat in uint v_id;
layout(location = 15) flat in uint v_person;
layout(location = 6) flat in vec4 v_tint;
layout(location = 7) flat in vec4 v_colors[3];
layout(location = 10) flat in vec4 v_outline;
layout(location = 11) in vec4 v_tangent;
layout(location = 12) flat in vec4 v_detail;
layout(location = 13) in vec3 v_position_raw;
layout(location = 14) in vec3 v_normal_raw;
layout(location = 13, component = 3) in float v_line;
layout(location = 14, component = 3) in float v_part;
layout(location = 0) out vec4 o_color;
#ifdef OWN_CLOTH
#include "fog.glsl"
layout(set = 4, binding = 0) uniform ClothFog { FogNumbers cloth_numbers; };
layout(set = 4, binding = 1) uniform samplerCube u_cloth_place;
layout(set = 4, binding = 2) uniform sampler2D u_cloth_behind;   // the depth where the low fog ends
#define OWN_FOG cloth_numbers
#define OWN_FOG_PLACE u_cloth_place
#include "fog.glsl"
#endif

// CharacterColors::Kind. The mask is linear, including when the base colour comes from an sRGB view.
const uint kSkin = 1u, kCloth = 2u, kFace = 3u, kHair = 4u, kEye = 5u, kBrow = 6u;
uint extra_index() { return v_surface.x == kNoMaterial ? 0u : v_id; }

#ifndef OWN_NO_TEXTURES
// Scars and tattoos lie over everything that is painted on the skin. n: the normal, which a scar dents.
vec3 body_art(vec3 color, inout vec3 n) {
    if (kCommon) return color;
    uvec3 art = extras[extra_index()].art.xyz;
    if (art.x != 0u) {
        vec4 scar = own_texture(art.x, v_uv);          // normal, share, depth
        if (art.y != 0u) scar = vec4(own_texture(art.y, v_uv).rg, scar.rg);
        color = mix(color, extras[extra_index()].scar.rgb, kind_of() == kFace ? scar.z : step(0.5, scar.z)) * (0.25 + 0.75 * scar.w);
        float along = dot(v_tangent.xyz, v_tangent.xyz);
        if (scar.z > 0.0 && along > 1e-12) {
            vec3 up = normalize(n), side = v_tangent.xyz * inversesqrt(along);
            vec2 bent = scar.xy * 2.0 - 1.0;
            float rise = sqrt(clamp(1.0 - dot(bent, bent), 0.0, 1.0));
            n = up * (1.0 + scar.z * (rise - 1.0)) + (side * bent.x + cross(up, side) * (v_tangent.w * bent.y)) * scar.z;
        }
    }
    if (art.z != 0u && own_texture(art.z, v_uv).r >= 0.5) color = extras[extra_index()].tattoo.rgb;
    return color;
}
#endif

// The value of one corner of a cell. The last bit of the phase decides it, so the order is fixed and is the game's: cells that share
// a corner get the same value, and no edge shows between them. The sine of a number this large may differ from card to card.
// Then the grains lie elsewhere, but still meet.
float grain(vec3 corner) {
    precise float column = corner.y * 78.233;
    precise float row = fma(corner.x, 12.9898, column);
    precise float phase = fma(corner.z, 56.787, row);
    precise float turns = phase * 0.159154937;
    precise float angle = turns * 6.28318548;
    precise float value = sin(angle) * 43758.5469;
    return fract(value);
}

// Matted hair is dark in grains: six layers of smooth noise, each twice as fine and half as strong. It is looked up
// at the point of the mesh before any bone, so it stays on its lock. A layer finer than a pixel would only flicker.
// There its mean stands in for it, which is what an average over the pixel comes to.
float hair_noise(vec3 at, float per_pixel) {
    float sum = 31.5, weight = 32.0;
    for (int i = 0; i < 6; ++i) {
        float seen = clamp(2.0 - per_pixel, 0.0, 1.0);
        if (seen <= 0.0) break;
        vec3 cell = floor(at), f = at - cell;
        vec3 next = vec3(ivec3(cell) + 1);   // added as integers: with a float sum neighbouring cells got different values on an Intel chip
        f *= f * (3.0 - 2.0 * f);
        vec4 row = vec4(mix(grain(cell), grain(vec3(next.x, cell.yz)), f.x), mix(grain(vec3(cell.x, next.y, cell.z)), grain(vec3(next.xy, cell.z)), f.x),
                        mix(grain(vec3(cell.xy, next.z)), grain(vec3(next.x, cell.y, next.z)), f.x), mix(grain(vec3(cell.x, next.yz)), grain(next), f.x));
        vec2 side = mix(row.xz, row.yw, f.y);
        sum += weight * seen * (mix(side.x, side.y, f.z) - 0.5);
        at *= 2.0;
        per_pixel *= 2.0;
        weight *= 0.5;
    }
    return sum / 63.0;
}

#ifndef OWN_NO_TEXTURES
// Woven cloth is never quite even: one soft picture of grain darkens its own colour, metal more than cloth. What is dyed takes it on through the
// colour below. Neither the crowd nor an outline has it.
float cloth_grain(float metal) {
    uint index = extra_index(), picture = extras[index].art.w;
    if (picture == 0u) return 1.0;
    vec2 range = extras[index].dyes[0].xy;
    float bright = own_texture(picture, v_uv).r;
    float limit = figure.shade.w > 0.0 ? figure.travel.w : 1.0;
    return mix(mix(0.5 * (range.x + range.y), range.y, bright), mix(range.x, range.y, bright), metal * limit);
}
#endif

vec3 character_color(vec3 base, out vec4 control) {
    control = vec4(0.0, 0.0, 1.0, 0.0);
    uint kind = kind_of();
    if (kind == kHair) {
        vec3 tips = mix(v_tint.rgb, v_colors[1].rgb, v_uv2.z * v_colors[1].a);
        vec3 hair = mix(tips, v_colors[0].rgb, v_uv2.w * v_colors[0].a);
        vec2 noise = extras[extra_index()].dyes[0].xy;
        if (!kCommon && noise.y > 0.0 && !is_line()) {   // an outline has none
            vec3 at = v_position_raw * noise.x + 100.0;   // as in the game, clear of the seam at zero
            float across = max(length(dFdx(at)), length(dFdy(at)));
            hair *= mix(1.0, hair_noise(at, across * exp2(frame.jitter.z)), noise.y);
        }
        return hair;
    }
    if (is_plain()) return base;
    vec3 color = base * v_tint.rgb;
    if (is_line() && kind != kCloth) return color;   // of a line only cloth is dyed
#ifndef OWN_NO_TEXTURES
    uint mask = v_surface.y;
    uint index = extra_index();
    uint markings = extras[index].maps.y;
    if (markings != 0u) {
        vec3 weights = own_texture(markings, v_uv).rgb;
        for (int i = 0; i < 3; ++i) color = mix(color, extras[index].dyes[i].rgb, weights[i]);
    }
    // Nails, where the vertices say so.
    if (kind == kSkin) color = mix(color, v_colors[1].rgb, v_uv2.z * v_colors[1].a);
    if (kind == kFace) {
        // The lower part of the atlas holds features already painted in their final colour.
        if (mask != 0u) {
            control = own_texture(mask, v_uv);
            vec2 m = control.rg;
            color = mix(color, v_colors[1].rgb, m.g * v_colors[1].a);
            color *= mix(vec3(1.0), v_colors[0].rgb, m.r * v_colors[0].a);
        }
        if (v_uv.y > 0.625) return base;
    } else if (kind == kBrow && mask != 0u) {
        control = own_texture(mask, v_uv);
    } else if (kind == kCloth && mask != 0u) {
        vec3 m = own_texture(mask, v_uv).rgb;
        vec3 dye = mix(mix(m.r * v_colors[0].rgb, v_colors[1].rgb, m.g), v_colors[2].rgb, m.b);
        vec3 bare = vec3(1.0) - m;
        float keep = pow(max(0.0, bare.x * bare.y * bare.z), 8.0);
        color = (dye + color * keep) * mix(color, vec3(1.0), keep);
    } else if (kind == kEye) {
        // The first special figure has eyes of its own: red ones that always glow, black where others are white.
        bool red = !kCommon && extras[index].tattoo.w == 1.0;
        vec3 ring = red ? vec3(0.2, 0.0, 0.0) : v_tint.rgb, white = red ? vec3(0.0) : v_colors[1].rgb;
        vec4 spot = red ? vec4(1.0, 0.0, 0.1, 1.0) : v_colors[0];
        if (mask == 0u) return ring;
        // The two eyes use mirrored UVs. Compare their orientation with the surface so
        // the sign survives a camera roll or a viewport flip.
        vec2 a = dFdx(v_uv), b = dFdy(v_uv);
        float facing = dot(cross(dFdx(v_world), dFdy(v_world)), v_normal);
        bool left = (a.x * b.y - a.y * b.x) * facing < 0.0;
        vec2 gaze = (v_colors[2].xy + (left ? v_detail.zw : v_detail.xy)) * 1.5;
        if (left) gaze.x = -gaze.x;
        vec2 uv = (v_uv - 0.5 + gaze) / max(v_colors[2].z, 0.001);
        // The glint follows the gaze only part of the way and moves independently of pupil dilation.
        vec2 glint = (v_uv - 0.5 + gaze * vec2(1.155, 0.45)) / max(v_colors[2].z, 0.001);
        if (!left) glint.x = -glint.x;
        if (v_surface.x != kNoMaterial && materials[v_surface.x].color[0] != 0u) {
            // A small tremor remains even when the gaze stops. These phases
            // are in radians per second, independently of the frame rate.
            vec4 wave = sin(character_scene.z * vec4(7.225661, 8.796457, -17.907074, -14.765482));
            vec2 drift = wave.xy * vec2(0.001, 0.0012) + wave.zw * vec2(0.0015, 0.0007);
            control = own_texture(materials[v_surface.x].color[0], clamp(glint + 0.5, 0.0, 1.0) + drift);
            control.g = base.g;   // the upper lid stays put as the pupil moves
        }
        uv /= max(0.001, mix(1.0, v_colors[2].w, clamp(1.0 - length(uv) / 0.08, 0.0, 1.0)));
        float iris = own_texture(mask, uv + 0.5).r;
        float w = clamp(0.5 * fwidth(iris), 0.001, 0.05);
        float highlight = clamp((uv.y + 0.02) / 0.12, 0.0, 1.0);
        vec3 inside = mix(ring, spot.rgb, highlight * step(0.5, spot.a));
        vec3 edge = ring * mix(1.0, 0.04, smoothstep(0.7 - w, 0.7 + w, iris));
        vec3 eye = mix(inside, edge, smoothstep(0.6 - w, 0.6 + w, iris));
        // On painted eyes the iris and its border follow exactly the same UV.
        uint detail = extras[index].maps.z;
        if (detail != 0u) eye = ring * own_texture(detail, uv + 0.5).rgb;
        control.a = 1.0 - smoothstep(0.99 - min(w, 0.01), 0.99 + min(w, 0.01), iris);
        if (red) control.rb = vec2(0.0, 1.0);   // neither glint nor flare
        return mix(white, eye, control.a);
    }
#endif
    return color;
}

// normal: where the point that looks at the sun's maps is moved to. Clothes go along their bumps, everybody else along the smooth mesh.
float character_shadow(vec3 normal) {
    float strength = lighting.scale.y;
    return strength > 0.0 ? mix(1.0, sun_visibility(v_world, normal), strength) : 1.0;
}

float character_cloud() {
    return lighting.fade.x > 0.0 ? cloud_light(v_world) : 1.0;
}

layout(std430, set = 3, binding = 3) readonly buffer CharacterExposure { float exposure, ev, valid, people, ev_people, relative; };
float paper_white() { return figure.offset.z > 0.0 ? figure.offset.z : 1.0; }

float people_factor() { return people > 0.0 ? people : 1.0; }
#include "characters_light.glsl"

// On bodies and clothes in a dark room, the light at the feet gives
// way to the surroundings seen from the head. The sheen and the edge
// of the figure are added later and keep their original brightness.
float foot_amount() {
    if (v_detail.z <= 0.0 || is_line()) return 0.0;
    // Transparent clothing uses the gradient even outside.
    if (character_scene.y > 0.0 && (kind_of() != kCloth || (v_surface.w & 2u) == 0u)) return 0.0;
    float t = clamp((v_world.y - v_detail.x) * v_detail.y, 0.0, 1.0);
    return (1.0 - (t < 0.5 ? 0.75 * t : 1.25 * t - 0.25)) * v_detail.z;
}
// A figure made of light only shines a little more there, whatever its colour.
float foot_glow() { return 0.075 * foot_amount(); }
vec3 foot_shade(vec3 lit, vec3 paint) {
    float amount = foot_amount();
    if (amount <= 0.0) return lit;
    vec3 ray = v_world - extras[extra_index()].head.xyz;
    // The game reads the cube turned round in z everywhere but here, so the feet get the light of the wall behind.
    vec3 fill = vec3(0.0);
    if (lighting.sun_color.w > 0.0 && dot(ray, ray) > 0.0)
        fill = lighting.sun_color.w * textureLod(irradiance, ray, 0.0).rgb;
    return lit * (1.0 - 0.7 * amount) + paint * (amount * fill);
}

// Where the normal changes a lot from pixel to pixel its small highlights would sparkle. They get wider there instead ("Improved Geometric
// Specular Antialiasing", Tokuyoshi and Kaplanyan 2019).
float widened(float rough, vec3 n) {
    vec3 a = dFdx(n), b = dFdy(n);
    float r2 = rough * rough;
    return sqrt(sqrt(min(r2 * r2 + min((dot(a, a) + dot(b, b)) / 6.2831853, 0.18), 1.0)));
}

// The sun, following light and mirror use limited metal. The room's
// diffuse light, lamps and ramp coordinate use the painted value.
// The solid parts of a crowd have no such light: they keep the ordinary one there.
float person_on_land() { return (v_surface.w & 272u) == 256u ? 0.0 : land_share(v_world); }
vec4 on_land = vec4(0.0);   // land_light.glsl: a person's whole light there, and its share. The line round them keeps the ordinary one
#ifdef OWN_CLOTH
vec3 cloth_mirrored = vec3(0.0);   // what the cloth mirrors of the place, without the sun and the lamps. It holds pi

// How much see-through cloth covers. Some of it closes where one looks along it, and where it mirrors a bright place.
float cloth_cover(float cover, Surface s, vec3 view) {
    vec2 denser = extras[extra_index()].dyes[2].xy;
    float nv = clamp(dot(s.normal, view), 1e-5, 1.0);
    cover += (1.0 - cover) * (1.0 - nv * nv) * denser.x;
    cover += (1.0 - cover) * clamp(0.3 / 3.14159265 * denser.y * dot(working_luminance, cloth_mirrored), 0.0, 1.0);
    return clamp(cover, 0.0, 1.0);
}
#endif

vec3 clothing_light(Surface s, vec3 color, vec3 view) {
    bool lit_itself = made_of_light() && !is_line();
    bool mirrors = figure_settings() || s.metal > 0.0 || s.roughness < 1.0;
    vec3 around, mirrored, dome;
    // All that it mirrors gets wider where the normal changes a lot. Only the following light that has a direction goes by the
    // roughness as painted, the one at the camera widens like a lamp.
    float rough = widened(s.roughness, s.normal);
    vec3 way = mirror_way(s.normal, view, rough);
    own_around(v_world, s.normal, way, rough, s.indoors, mirrors,
               2.0, !figure_settings(), dome, around, mirrored);
    vec3 bounce;
    around = figure_ambient(around, dome, bounce);
    FigureLight key = figure_light(s.normal);
    float cosine = dot(s.normal, key.direction);
    float edge = edge_amount(s.normal, view, extras[extra_index()].edge.x, s.normal.y);
    float limit = figure_settings() ? figure.travel.w : 1.0;
    vec3 paint = color * (1.0 - s.metal);
    vec3 sun_paint = color * (1.0 - s.metal * limit);
    float occlusion = 1.0;
    float visibility = min(key.visibility, key.fine);
    vec3 response = vec3(max(0.0, cosine) * visibility);
    on_land.a = person_on_land();
    float land_cosine = dot(s.normal, lighting.land_way.xyz);
    vec3 land_response = vec3(max(0.0, land_cosine) * visibility);
    vec3 actor = vec3(0.0);
#ifndef OWN_NO_TEXTURES
    uint ramp = extras[extra_index()].maps.x;
    uint multi = v_surface.x == kNoMaterial ? 0u : materials[v_surface.x].surface[0];
    if (ramp != 0u && multi != 0u) {
        vec3 control = own_texture(multi, v_uv).rgb;
        occlusion = control.b;
        vec3 direct = costume_ramp(ramp, 0.5 + 0.5 * cosine, key.visibility, control, key.fine);
        response = shaded_response(direct, key.visibility, false);
        if (on_land.a > 0.0) land_response = shaded_response(costume_ramp(ramp, 0.5 + 0.5 * land_cosine, key.visibility, control, key.fine), key.visibility, false, character_scene.x);
        if (follower_mode() == 3.0) {
            float h = 0.5 + 0.5 * dot(s.normal, actor_direction(view));
            actor = figure.actor.rgb * shaded_response(costume_ramp(ramp, h, 1.0, control, key.fine), 1.0, true);
        }
    } else
#endif
    {
        actor = plain_follower(s.normal, view, key.fine, true);
    }
    vec3 diffuse = sun_paint * (key.color * response + actor);
    // In the highlight of a lamp the metal is as painted, but what bounces is not.
    Shine shine = shine_of(s.normal, view, rough, mix(vec3(0.04), color, s.metal));
    vec3 bounces = lamp_bounces(mix(vec3(0.04), color, s.metal * limit), rough, dot(view, s.normal));
    if (!lit_itself) diffuse += figure_lamps(paint, s.normal, s.normal, view, edge, occlusion, shine, bounces);
    diffuse += actor_point(paint, s.normal, view, occlusion, shine, bounces);
    vec3 reflected = vec3(0.0);
    vec3 highlights = vec3(0.0);
    if (mirrors) {
        vec3 spec = mix(vec3(0.04), color, s.metal * limit);
        reflected = figure_reflection(mirrored, spec, rough, dot(view, s.normal), false);
#ifdef OWN_CLOTH
        cloth_mirrored = reflected;
#endif
        if (!is_line()) {      // the line around a figure has none
            vec3 threads = cloth_threads();
            if (cosine > 0.0) {
                vec3 bounces;
                mirrored_share(spec, rough, clamp(dot(view, s.normal), 1e-5, 1.0), bounces);
                // An eighth of the sun's stays in its shadow.
                highlights = key.color * bounces * thread_shine(s.normal, view, key.direction, threads, rough, spec, s.metal,
                                                                mix(0.125 * character_scene.y, 1.0, visibility));
            }
            if (follower_mode() >= 3.0)
                highlights += figure.actor.rgb * thread_shine(s.normal, view, actor_direction(view), threads, s.roughness, spec, s.metal * limit, 1.0);
        }
    }
    if (on_land.a > 0.0) {
        vec3 spec = mix(vec3(0.04), color, s.metal);
        vec3 shine = vec3(0.0);
        if (land_cosine > 0.0) {
            vec3 bounces;
            mirrored_share(mix(vec3(0.04), color, s.metal * limit), rough, clamp(dot(view, s.normal), 1e-5, 1.0), bounces);
            shine = bounces * occlusion * thread_shine(s.normal, view, lighting.land_way.xyz, cloth_threads(), rough, spec, s.metal, 0.125 + 0.875 * visibility);
        }
        on_land.rgb = land_figure(paint, land_response, shine);
    }
    vec3 indirect = paint * bounce + reflected;
    if (lit_itself) return foot_glow() + diffuse + highlights * occlusion + figure_rim(key, s.normal, view, indirect / 3.14159265, edge, occlusion);
    vec3 rim = figure_rim(key, s.normal, view, indirect, edge, occlusion);
    vec3 ambient = (paint * around + reflected) * mix(0.5 * color, vec3(1.0), occlusion);
    return (foot_shade(diffuse + ambient + highlights * occlusion, paint) + rim) * lighting.scale.x;
}

// What the ramp gives the hull for a light at this cosine.
vec3 line_response(float sun, float visibility) {
    vec3 response = vec3(max(sun, 0.0) * visibility);
#ifndef OWN_NO_TEXTURES
    float h = 0.5 + 0.5 * sun;
    if (kind_of() == kCloth) {
        uint ramp = extras[extra_index()].maps.x;
        if (ramp != 0u) {
            vec3 margin = costume_margin(ramp);
            response = costume_color(ramp, clamp(vec3(h, 0.0, 1.0 - visibility), margin, 1.0 - margin));
            response = tinted_ramp(response, 0.5) * mix(character_scene.x * character_scene.y, 1.0, visibility);
        }
    } else if (uint(v_tint.w) != 0u) {
        uint ramp = uint(v_tint.w);
        vec2 margin = 0.5 / vec2(textureSize(textures[nonuniformEXT(ramp)], 0));
        response = textureLod(textures[nonuniformEXT(ramp)], clamp(vec2(h, 1.0 - visibility), margin, 1.0 - margin), 0.0).rgb;
        response = tinted_ramp(response, 0.5) * mix(character_scene.x * character_scene.y, 1.0, visibility);
    }
#endif
    return response;
}

// The hull round a figure is lit by a simpler rule: one look at the ramp, without the shadow the figure throws on itself, and nothing that is painted
// besides the colour. The ramp of skin is read across all its rows, so everybody's line has the same colour. No highlight, edge or following light.
vec3 line_light(vec3 paint, vec3 n, vec3 view) {
    FigureLight key = figure_light(n);
    vec3 incident, mirrored, bounce, dome;
    float indoors = v_surface.x != kNoMaterial ? indoors_of(v_surface.x, v_uv2) : 0.5;
    own_around(v_world, n, mirror_way(n, view, 1.0), 1.0, indoors, figure_settings(), 2.0, false, dome, incident, mirrored);
    vec3 lit = paint * figure_ambient(incident, dome, bounce);
    if (figure_settings() && lighting.sun_color.w > 0.0) lit += 0.02 * figure.scales.w * saturation(mirrored, figure.scales.z);
    float sun = dot(n, key.direction);
    vec3 response = line_response(sun, key.visibility);
    Shine none = shine_of(n, view, 1.0, vec3(0.04));
    lit += paint * key.color * response + actor_point(paint, n, view, 1.0, none, vec3(0.0));
    lit += figure_lamps(paint, n, n, view, 0.0, 1.0, none, vec3(0.0));
    return lit * lighting.scale.x;
}

vec3 character_light(vec3 color, vec3 n, vec4 control, vec3 view) {
    uint kind = kind_of();
    bool lit_itself = made_of_light() && !is_line();
    if (lit_itself && kind == kEye) color = vec3(8.0);   // white and bright all over
    FigureLight key = figure_light(n);
    bool hair = kind == kHair || kind == kBrow;
    float occlusion = (kind == kFace || hair) ? control.b : 1.0;
    float local_ao = kind == kFace ? mix(0.4 + 0.6 * occlusion, occlusion, max(key.raw, character_scene.y)) : occlusion;
    float metal = hair ? control.r : 0.0;
    vec3 paint = color * (1.0 - metal);
    float rough = kind == kEye ? kMinRoughness : hair ? max(1.0 - control.g, kMinRoughness) : 1.0;
    vec3 way = mirror_way(n, view, rough);
    vec3 incident, mirror_light, bounce, dome;
    float indoors = v_surface.x != kNoMaterial ? indoors_of(v_surface.x, v_uv2) : 0.5;
    own_around(v_world, n, way, rough, indoors, figure_settings(), 2.0, false, dome, incident, mirror_light);
    vec3 around = figure_ambient(incident, dome, bounce);
    vec3 spec = mix(vec3(0.04), color, metal);
    vec3 mirrored = figure_settings() ? figure_reflection(mirror_light, spec, rough, dot(n, view), kind == kEye) : vec3(0.0);
    vec3 indirect = paint * bounce + mirrored;
    vec3 ambient = (paint * around + mirrored) * mix(0.5 * color, vec3(1.0), local_ao);
    vec4 head = extras[extra_index()].head;
    vec3 edge_normal = n, lamp_normal = n;
    float scale = extras[extra_index()].edge.x;
    float lamp_edge = kind == kEye ? 0.0 : edge_amount(n, view, scale, n.y);
    float edge = lamp_edge;
    if (head.w > 0.0 && (kind == kFace || kind == kHair)) {
        vec3 away = v_world - head.xyz;
        away *= inversesqrt(max(dot(away, away), 1e-20));
        if (kind == kFace) {
            lamp_normal = n + away;
            lamp_normal *= inversesqrt(max(dot(lamp_normal, lamp_normal), 1e-20));
        } else {
            // Only the hair's sun and sky edges bend away from the head.
            // The upward weight and lamp edges keep the mesh normal.
            edge_normal = normalize(n - view * (0.5 * dot(away, frame.clip[3].xyz)));
            edge = edge_amount(edge_normal, view, scale, n.y);
        }
    }
    vec3 bounces = lamp_bounces(spec, rough, dot(n, view));
    if (kind == kEye) bounces = vec3(float(bounces.x > 0.0));   // it is wet, and smooth throughout
    Shine shine = shine_of(n, view, rough, spec);
    vec3 lamps = lit_itself && kind != kHair ? vec3(0.0) : figure_lamps(paint, n, lamp_normal, view, lamp_edge, local_ao, shine, bounces);
    vec3 point = actor_point(paint, n, view, local_ao, shine, bounces);
    if (lit_itself) {
        // What is left of the place: its colours in the edge, and the lamps in the shine of hair. They hold pi, the figure's own light does not.
        ambient = vec3(0.0);
        indirect /= 3.14159265;
        lamps /= 3.14159265;
    }
    vec3 sky_edge = kind == kFace ? indirect * occlusion : indirect;
    vec3 rim = figure_rim(key, edge_normal, view, sky_edge, edge, occlusion);
    float sun = dot(n, key.direction);
    on_land.a = person_on_land();
    float land_sun = dot(n, lighting.land_way.xyz);
#ifndef OWN_NO_TEXTURES
    uint ramp = uint(v_tint.w);
    if (kind == kFace && v_uv.y > 0.65 && v_uv.x < 0.55 && v_detail.w > 0.0) ramp = uint(v_detail.w);
    if (ramp != 0u) {
        bool skin = kind == kSkin || (kind == kFace && ramp == uint(v_tint.w));
        float h = 0.5 + 0.5 * sun;
        vec3 response = painted_ramp(ramp, h, key.visibility, occlusion, skin, key.fine);
        if (skin || kind == kFace) response *= mix(0.7 + 0.3 * clamp(sun, 0.0, 1.0), 1.0, key.fine);
        if (hair) response *= min(1.0, 0.71 + 0.645 * h * h);
        vec3 direct = shaded_response(response, key.visibility, false);
        if (on_land.a > 0.0) {       // no eyelid's shade, no colours by detail and no softer fine shadow there
            float h3 = 0.5 + 0.5 * land_sun;
            vec3 there = painted_ramp(ramp, h3, key.visibility, occlusion, skin, key.fine);
            if (hair) there *= min(1.0, 0.71 + 0.645 * h3 * h3);
            on_land.rgb = land_figure(paint, shaded_response(there, key.visibility, false, character_scene.x), vec3(0.0));
        }
        vec3 actor = vec3(0.0);
        if (follower_mode() == 3.0 || follower_mode() == 4.0) {
            float h2 = 0.5 + 0.5 * dot(n, actor_direction(view));
            vec3 fill = painted_ramp(ramp, h2, 1.0, occlusion, skin, key.fine);
            if (hair) fill *= min(1.0, 0.71 + 0.645 * h2 * h2);
            actor = figure.actor.rgb * shaded_response(fill, 1.0, true);
        }
        if (kind == kEye) {
            vec2 margin = 0.5 / vec2(textureSize(textures[nonuniformEXT(ramp)], 0));
            vec2 uv = clamp(vec2(1.0 - control.g, 1.0 - key.raw), margin, 1.0 - margin);
            vec3 eyelid = textureLod(textures[nonuniformEXT(ramp)], uv, 0.0).rgb;
            vec3 flare = vec3(1.0, 0.023, 0.06) * max(0.0, 1.0 - control.b - control.r);
            vec3 sun_light = key.color * mix(character_scene.x * character_scene.y, 1.0, key.visibility);
            // The bright core and the red flare stay at a fixed display level.
            // Away from them the brightest incident source drives the glint.
            float reflected = clamp(control.b - float(control.r > 0.5), 0.0, 1.0);
            if (lit_itself) return (color * direct + (vec3(control.r) + flare) * mix(2.0 * paper_white(), 1.57079633, reflected)) * eyelid;
            // The sun uses the ramp before the shade floor, in radiance.
            // Only lamps, the camera point and the probes get the 32x gain.
            vec3 probes = 32.0 * indirect;
            vec3 sources = max(probes, 32.0 * max(lamps, point));
            sources = max(sources, mix(probes, 3.14159265 * sun_light * response, 0.6 + 0.4 * key.raw));
            vec3 glint = mix(vec3(2.0 * paper_white() * character_staged.x / max(exposure * people_factor(), 1e-8)),
                             sources * lighting.scale.x, reflected);
            vec3 pigment = ambient + color * (key.color * direct + actor) + lamps + point;
            return (pigment * lighting.scale.x + (vec3(control.r) + flare) * glint) * eyelid;
        }
        vec3 lit = ambient + paint * (key.color * direct + actor) + point;
        if (!lit_itself) lit += lamps;
        if (kind == kSkin) lit = lit_itself ? lit + foot_glow() : foot_shade(lit, paint);
        lit += rim;
        if (!is_line() && (kind == kHair || kind == kFace || kind == kSkin)) {
            vec2 shift = vec2(dot(n, normalize(frame.clip[0].xyz)), dot(n, normalize(frame.clip[1].xyz)));
            vec3 sheen = vec3(0.0);
            if (kind == kHair && v_surface.y != 0u) {
                vec3 gloss = own_texture(v_surface.y, v_uv2.xy + clamp(shift * vec2(1, -1), -0.1, 0.1)).rgb;
                sheen = (2.0 - character_scene.y) * gloss * mix(v_colors[2].rgb, vec3(1.0), gloss) * exp2(clamp(v_colors[2].a, -16.0, 16.0));
                // dot(n, reflect(-light, n)) is just dot(n, light).
                sheen *= mix(1.0, 0.25 + 0.75 * max(sun, 0.0), character_scene.y);
            } else if (kind != kHair && has_textures(v_surface.x) && materials[v_surface.x].color[0] != 0u) {
                vec2 at = v_uv + shift * vec2(0.01, -0.003);
                float mask = 1.0 - own_texture(materials[v_surface.x].color[0], at).a;
                sheen = vec3(mask * (2.0 - character_scene.y));
            }
            // Only the main glint uses an unpainted radiance. The indirect
            // and following sources already include the material's colour.
            vec3 shade = response * mix(character_scene.x * character_scene.y, 1.0, key.visibility);
            vec3 light = key.color * shade * (0.25 * 3.14159265 * key.raw) + indirect * 5.0 + paint * actor + lamps;
            if (lit_itself && kind != kHair) {
                light = vec3(0.25 * 3.14159265);
                sheen /= 2.0 - character_scene.y;
            }
            vec3 highlight = sheen * max(0.0, dot(n, view)) * light;
            lit += kind == kHair ? highlight : to_working(highlight);
        }
        if (kind == kFace || hair) {
            vec3 factor = v_detail.rgb;
            if (kind == kFace) factor.r *= 2.0;
            lit *= mix(vec3(1.0), factor, control.a);
        }
        return lit_itself ? lit : lit * lighting.scale.x;
    }
#endif
    vec3 main_light = key.color * (max(0.0, sun) * min(key.visibility, key.fine));
    if (on_land.a > 0.0) on_land.rgb = land_figure(paint, vec3(max(0.0, land_sun) * min(key.visibility, key.fine)), vec3(0.0));
    vec3 lit = ambient + paint * (main_light + plain_follower(n, view, key.fine, false)) + point;
    if (lit_itself) return lit + rim + (kind == kSkin ? foot_glow() : 0.0);
    lit += lamps;
    if (kind == kSkin) lit = foot_shade(lit, paint);
    return (lit + rim) * lighting.scale.x;
}

// The game composites the rim after metering. Convert its display value back
// into scene light so applying the final exposure leaves its brightness alone.
// A new view starts with its CPU estimate. When metering the whole image
// the accent can itself affect that measurement, unlike the later game pass.
vec3 accent_light(vec3 value) {
    return exposure > 0.0 ? value / exposure : vec3(0.0);
}
// The same for what people show of themselves. It gets darker and brighter with them where a scene wants that.
vec3 figure_accent(vec3 value) { return accent_light(value) * character_staged.x; }

// The separate rim pass reconstructs abs(view normal.z) from the two stored
// components. Here we still have the normal. It is added in exposed units before
// the fog and the effects, in the game after both fogs. So it is brighter here by what
// they take at the figure's head, which is the fraction beside the pattern: twenty
// times at most, where the figure itself is hardly seen any more.
vec3 character_rim(uint index, vec3 normal) {
    float packed_mode = extras[index].dyes[2].w;
    int mode = int(packed_mode);
    if (kCommon || mode == 0) return vec3(0.0);
    float left = max(1.0 - (packed_mode - float(mode)), 0.05);
    // The post pass adds literal channels to the working image, without a matrix.
    const vec3 colors[5] = vec3[5](vec3(0, 0, 1), vec3(1, 0, 0), vec3(1, 1, 0), vec3(0, 1, 0), vec3(0, 1, 1));
    vec3 forward = frame.clip[3].xyz;
    if (dot(forward, forward) < 1e-12) forward = cross(frame.clip[0].xyz, frame.clip[1].xyz);
    forward *= inversesqrt(max(dot(forward, forward), 1e-12));
    float edge = 1.0 - min(1.0, abs(dot(forward, normal)));
    float wave = 0.5 + 0.5 * sin(character_scene.z * radians(80.0));
    return accent_light(colors[mode - 1] * (edge * wave * character_scene.w / left));
}

#ifdef OWN_CLOTH
// See-through people are drawn on the finished scene. In the game their program has the fog by distance, without the box, and the low fog comes after them
// and goes by what is behind. For one pixel that is the same as this, as long as that fog leaves the saturation of the mix alone.
// It is not where one looks through a part that is in the depths: what is behind keeps the low fog of its own distance, in the game it gets this part's.
vec3 cloth_fog(vec3 lit, bool outline) {
    vec3 way = v_world - frame.eye.xyz, forward = frame.clip[3].xyz;
    float scale = dot(forward, forward);
    if (scale < 1e-12) return lit;                 // from no place: the last step lays none either
    lit = fogged_cloth_at(lit, way);
    if (outline && cloth_numbers.kind.w != 0u) return fogged_low_at(lit, way);   // it is in the ground's depth itself
    float low = texelFetch(u_cloth_behind, ivec2(gl_FragCoord.xy), 0).x;
    if (low <= 0.0 && cloth_numbers.kind.y == 0u) return lit;
    // The way goes on to what is behind: w of clip space over that of this point. A depth is its far limit plus a constant over w.
    float limit = dot(frame.clip[2].xyz, forward) / scale;
    float farther = min((gl_FragCoord.z - limit) / max(low - limit, 1e-9), 20000.0 * gl_FragCoord.w);   // the end of the sight, as in final.frag
    return fogged_low_at(lit, way * farther);
}
#endif

// A unit that has acted keeps a tenth of its colour's strength and 0.3 of its
// brightest channel. In hue, saturation and value that is this mix, so the
// colour's scale does not matter and the exposure can follow later.
vec3 acted_grey(vec3 lit, float share) {
    vec3 grey = 0.3 * mix(vec3(max(lit.r, max(lit.g, lit.b))), lit, 0.1);
    return mix(lit, grey, share);
}

void main() {
    bool outline = is_line();
    bool fabric = is_plain() || kind_of() == kCloth;
    vec3 n = v_normal;
    if (dot(n, n) < 1e-12) {
        n = cross(dFdx(v_world), dFdy(v_world));
        // The surface helper handles back faces for fabric. The other kinds
        // need a visible-side normal directly.
        if ((!fabric || gl_FrontFacing) == (dot(n, v_world - frame.eye.xyz) > 0.0)) n = -n;
        if (dot(n, n) < 1e-30) n = vec3(0.0, 1.0, 0.0);
    }
    Surface s;
    if (fabric) {
        s = own_surface(v_surface.x, v_id, v_uv, v_uv2, n, v_tangent);
        // The expanded hull keeps the original outward normal, including its bump.
        if (outline && !gl_FrontFacing && (v_surface.x == kNoMaterial || materials[v_surface.x].back_turns != 0u)) {
            s.normal = -s.normal;
            s.smooth_normal = -s.smooth_normal;
        }
        if (!kCommon && (v_surface.w & 16u) != 0u) on_ground(v_surface.x, v_world, v_uv2, s);
    } else {
        s = own_surface(v_surface.x, v_id, v_uv, v_uv2);
        // The multi-purpose face and hair maps encode tint weights, not metal or roughness.
        if (v_surface.x != kNoMaterial)
            s.glow = vec3(materials[v_surface.x].glow[0], materials[v_surface.x].glow[1], materials[v_surface.x].glow[2]);
    }
    bool blend = (v_surface.w & 2u) != 0u;
    MarkGradients gradients = mark_gradients(v_world);
    real_surface = cross(dFdx(v_world), dFdy(v_world));
    if ((v_surface.w & 1u) != 0u && kind_of() != kBrow && s.alpha < 0.5) discard;   // of brows only the shadow has holes
    bool denser = false;
#ifdef OWN_CLOTH
    denser = kind_of() == kCloth && extras[extra_index()].dyes[2].xy != vec2(0.0);
#endif
    if (blend && !outline && s.alpha <= 0.0 && !denser && (v_surface.w & 32u) == 0u) discard;   // what goes into the depth first has no holes there in the game
    if (!kCommon && character_faded(v_surface.w, dot_step())) discard;
    // The cells are the game's pixels, so that a larger picture looks as closely woven.
    if (!is_plain() && made_of_light() && light_hole(uvec2(gl_FragCoord.xy / max(frame.eye.w, 1.0)))) discard;
    if (is_plain() && (v_surface.w & 16u) != 0u && v_surface.x != kNoMaterial) {
        uint dots = v_surface.w >> 8u & 65535u;             // short_dots in own_characters.cpp
        if (dots != 0u) {
            uint share = dots - 1u >> 1u;
            dots = 1u + ((share << 2u | share >> 12u) << 1u | (dots - 1u & 1u));
        }
        if (faded(v_surface.x, v_world, dots, v_surface.y)) discard;
    }
    vec4 control;
#ifndef OWN_NO_TEXTURES
    if (kind_of() == kCloth && !outline) s.color *= cloth_grain(s.metal);
#endif
    vec3 color = character_color(s.color, control);
    if (!is_plain()) n = normalize(n);
#ifndef OWN_NO_TEXTURES
    // Where a scar only partly shows its normal is shorter than one, and the skin a little darker for it. So it stays that long, as in the game.
    if (!outline && (kind_of() == kSkin || kind_of() == kFace)) color = body_art(color, n);
    // Opaque hair uses alpha to mix in the shade tint. For an explicit
    // cut-out or blend, assume it describes coverage alone until captured.
    if (kind_of() == kHair && has_textures(v_surface.x))
        control = vec4(s.color, (v_surface.w & 3u) == 0u ? s.alpha : 0.0);
#endif
    if (outline) color = mix(color, v_outline.rgb, v_outline.a);
    vec3 view = normalize(frame.eye.xyz - v_world);
#ifdef OWN_SURFACES
    vec3 around = vec3(0.0);
    vec4 sun = vec4(0.0);
#endif
    // Keep body parts in the person mask even while their material is missing.
    bool person = kCommon || (v_surface.w & 16u) == 0u;
    float visibility = 1.0;
    vec3 lit;
    vec3 mark_light = vec3(0);
    if (is_plain()) {
        s.color = to_working(min(color, vec3(1.0)));       // as in world_surface.glsl
        if (!person && !blend && !outline) mark_light = ground_marks(v_surface.x, v_world, gradients, valid > 0.0 ? exposure_to_come(relative) : 0.0, s);
        if (!person && lighting.mirror.y > 0.0) visibility = capsule_visibility(v_world, s.normal);
#ifdef OWN_SURFACES
        lit = scenery_light(v_world, s, around, sun, visibility, person);
#else
        lit = scenery_light(v_world, s, visibility, person);
#endif
    }
    else if (outline) lit = line_light(to_working(color), normalize(n), view);
    else if (kind_of() == kCloth) lit = clothing_light(s, to_working(color), view);
    else lit = character_light(to_working(color), n, control, view);
    uint special = is_plain() || outline ? 0u : special_kind();
    if (special == 2u) lit = figure_accent(kMadeOfLight * lit);
#ifdef OWN_SURFACES
    vec3 received = lit;
#endif
    uint index = extra_index();
#ifndef OWN_NO_TEXTURES
    if (!kCommon && !blend) dissolve_cut(index, v_position_raw, v_normal_raw, v_world);
    if (kind_of() == kEye) s.glow += (special == 2u ? vec3(8.0) : color) * control.a * (special == 1u ? 4.0 : extras[index].dyes[1].w);
    vec4 pulse = extras[index].pulse;
    if (!kCommon && pulse.x > 0.0 && pulse.w > 0.0) {
        float wave = pow(max(0.5 + 0.5 * sin(character_scene.z * 6.2831853 / pulse.w), 0.0), 0.25);
        s.glow *= exp2((pulse.y - pulse.z) * (1.0 - wave) * pulse.x);
    }
#endif
    if (outline) lit *= 0.39229205;   // the hull darkens the shaded surface, including its light
    if (!is_plain() && special != 2u) lit *= people_factor();
    if (special == 1u || special == 3u) {
        // A glow toward the edges in a colour as it is shown, whatever the light and the measured exposure.
        float away = clamp(1.0 - max(dot(fabric ? s.normal : normalize(n), view), 0.0) / 0.7, 0.0, 1.0);
        lit += figure_accent((special == 1u ? vec3(0.2, 0.1, 0.8) : vec3(0.4, 0.5, 0.8)) * (away * away * (3.0 - 2.0 * away)));
    }
    // A garment turns grey together with its glow. The iris keeps its glow, and
    // the hull around the figure its colour.
    float acted = kCommon || outline || is_plain() ? 0.0 : blend ? abs(extras[index].scar.w) : max(extras[index].scar.w, 0.0);
    if (acted > 0.0 && kind_of() != kCloth) lit = acted_grey(lit, acted);
    if (!outline) {
        if (is_plain()) {
            // Hold back a glow in stops on a cut just like the rigid world.
            // Only the figures' own accents can use the estimate in that frame.
            vec3 glow = to_working(s.glow);
            bool shown = v_surface.x != kNoMaterial && (materials[v_surface.x].flags & 128u) != 0u;
            lit += glow_left * (shown ? shown_glow(glow, valid > 0.0 ? exposure_to_come(relative) : 0.0) : glow * lighting.scale.x);
            lit += glow_left * mark_light;
        } else {
            // Garment emission is already in working colours. Iris emission
            // inherits the eye pigment. Both have a fixed display brightness.
            vec3 glow = kind_of() == kCloth ? s.glow : to_working(s.glow);
            lit += figure_accent(special == 2u ? kMadeOfLight * glow : glow);
        }
    }
    if (acted > 0.0 && kind_of() == kCloth) lit = acted_grey(lit, acted);
    // It takes the place of the edges, the lamps and the glow too, and knows no exposure for people. A unit that has acted is grey in it as well.
    if (acted > 0.0) on_land.rgb = acted_grey(on_land.rgb, acted);
    if (on_land.a > 0.0) lit = mix(lit, on_land.rgb, on_land.a);
    // Skills can turn a unit white. The pulse that marks its side comes later.
    if (!kCommon && !outline && !is_plain()) {
        float flash = extras[index].dyes[0].w;
        if (flash < 0.0) lit *= 1.0 + flash;
        if (flash > 0.0) lit = mix(lit, accent_light(vec3(paper_white())), flash);
    }
    if (!outline && !blend) lit += character_rim(index, fabric ? s.normal : normalize(n));
#ifdef OWN_CLOTH
    if (denser && !outline) s.alpha = cloth_cover(s.alpha, s, view);
    lit = cloth_fog(lit, outline);
#endif
    // It is the sum that must fit in the half-float scene target, including
    // coincident bright glow and rim at very low exposures.
    o_color = vec4(clean(lit), blend && !outline ? s.alpha : 1.0);
#ifdef OWN_SURFACES
    if (!fabric) {
        s.normal = normalize(n);
        s.metal = 0.0;
        s.roughness = 1.0;
    }
    write_surface(s, v_surface.x, person, around, sun, received, o_color.rgb, visibility);
    // A figure's hull has no line in it, and gives its own colour to the lines beside it.
    if (person && outline) write_hull(o_color.rgb);
    else if (person) write_figure(fabric ? s.normal : normalize(n), s.alpha * v_line, v_part, o_color.rgb * (1.0 - v_outline.w));
    // Only the dungeon sense needs the visible side. Scenery uses these
    // same high bits for the caster and the mark that skips dark corners.
    if (person && (v_surface.w & 128u) != 0u) {
        uint side = uint(v_outline.z);
        uvec2 tag = uvec2(round(o_surface.ba * 255.0)) & uvec2(63u, 191u);
        tag |= uvec2((side & 3u) << 6, (side & 4u) << 4);
        o_surface.ba = vec2(tag) / 255.0;
    }
#endif
}
