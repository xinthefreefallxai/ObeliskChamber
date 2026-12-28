// The world's fragment shader. world.frag draws solid materials, world_cut.frag those with holes, world_plain.frag any without textures, and
// world_view.frag shows one property of the surfaces instead of the picture ([gfx] own_surface_view).
#include "frame.glsl"
#include "world_push.glsl"
#define OWN_MIP_BIAS frame.jitter.z
#define OWN_TIME push.time
// Programs of their own for materials without the looks that few have: no layer is tiled or has real depth, it is no thin film, is not moved by pictures,
// does not take the look of the ground, and no pattern moves over its glow (Textures::common). They are for places where no rectangle shines and no land has a
// light of its own. What nobody of them has is then not even in the program: it takes the card room for each point, also where it is not seen.
layout(constant_id = 1) const uint kLooks = 0u;   // 0: whatever comes, 1: only one layer and no glow either (Textures::one_layer), 2: common
const bool kOneLayer = kLooks == 1u, kCommon = kLooks != 0u;
#define OWN_LOOKS
#ifndef OWN_NO_TEXTURES
#define OWN_LAMP_SHADOWS
#endif
#include "lighting.glsl"
#include "material.glsl"
#include "scenery_light.glsl"
#include "ground_marks.glsl"
#include "capsules.glsl"
#include "scenery_look.glsl"
#include "clean.glsl"
layout(location = 0) in vec3 v_world;
layout(location = 1) in vec3 v_normal;
layout(location = 2) in vec2 v_uv;
layout(location = 3) in vec4 v_uv2;
layout(location = 4) flat in uint v_material;   // its number in the material list
layout(location = 5) flat in uint v_id;
layout(location = 6) in vec4 v_tangent;
layout(location = 7) flat in vec3 v_gust;
#ifdef OWN_CUT_OUT
layout(location = 8) flat in uint v_dots;
#endif
layout(std430, set = 3, binding = 1) readonly buffer Measured { float in_use[5], relative; };   // the first of final_exposure.glsl, when push.exposure is 0
layout(location = 0) out vec4 o_color;          // linear

// A thin film over the surface: each colour comes and goes in waves of its own with the angle that it is seen from.
void thin_film(uint index, vec3 normal, inout Surface s) {
#ifndef OWN_NO_TEXTURES
    if (kCommon || index == kNoMaterial || (materials[index].flags & 32u) == 0u) return;
    vec4 a = materials[index].extra[0], b = materials[index].extra[1], c = materials[index].extra[2];
    vec3 eye = normalize(frame.eye.xyz - v_world), n = normalize(normal), t = dot(v_tangent.xyz, v_tangent.xyz) > 1e-12 ? normalize(v_tangent.xyz) : vec3(0.0);
    float noise = 0.0;
    if (materials[index].pattern != 0u)
        noise = own_texture(materials[index].pattern, v_uv * c.w - vec2(dot(t, eye), dot(cross(n, t) * v_tangent.w, eye)) * materials[index].extra[3].x).x;
    float amount = a.x * mix(1.0, clamp((noise + c.z) * c.y, 0.0, 1.0), c.x);
    if (amount <= 0.0) return;
    float way = abs(dot(eye, s.normal)) * a.w - b.x;
    vec3 wave = -0.5 * cos(vec3(1.0 - 0.29 * a.z, 1.0 - 0.13 * a.z, 1.0) * way * 35.0);
    vec3 film = 0.5 + wave * (1.0 - way);
    film *= film * b.yzw;
    if (a.y > 0.0) {
        float most = max(film.r, max(film.g, film.b)), least = min(film.r, min(film.g, film.b));
        amount = most > 0.0 ? amount * pow(abs((most - least) / most), a.y) : 0.0;
    }
    s.color = mix(s.color, film, amount);
#endif
}

// What the pictures of baked.glsl say about the colour is in v_uv2.
void moved_by_pictures(uint index, inout Surface s) {
    s.color *= v_uv2.rgb;
    if (materials[index].sway != 6u) return;
    s.color = v_uv2.rgb;                  // it has no textures
    s.metal = materials[index].extra[2].x;
    s.roughness = materials[index].extra[2].y;
}

#ifdef OWN_DEPTH_ONLY
// Where a thing with holes is there. world.frag gives those points their colour.
void main() {
    if (v_material == kNoMaterial) return;
    find_net(v_material, v_uv);
    float alpha = has_textures(v_material) ? cover_of(v_material, layer_texture(v_material, 0, materials[v_material].color[0], v_uv)) : 1.0;
    if ((alpha < 0.5 && materials[v_material].cut_out != 0u) || faded(v_material, v_world, v_dots, push.near_fade)) discard;
    o_color = vec4(0.0);                        // the pipeline does not write it
}
#else
void main() {
    vec3 n = v_normal;
    if (dot(n, n) < 1e-12) {                    // the mesh has none: the triangle's own, on the side that is seen (own_surface turns it)
        n = cross(dFdx(v_world), dFdy(v_world));
        if (gl_FrontFacing == (dot(n, v_world - frame.eye.xyz) > 0.0)) n = -n;
        if (dot(n, n) < 1e-30) n = vec3(0.0, 1.0, 0.0);
    }
#ifndef OWN_NO_TEXTURES
    if (!kCommon && v_material != kNoMaterial && (materials[v_material].flags & 2048u) != 0u)
        first_moved = deep_place(v_material, v_uv, frame.eye.xyz - v_world, normalize(n), v_tangent);
#endif
    Surface s = own_surface(v_material, v_id, v_uv, v_uv2, n, v_tangent);
    s.color *= v_gust;
    if (!kCommon && v_material != kNoMaterial && materials[v_material].sway > 3u) moved_by_pictures(v_material, s);
    thin_film(v_material, n, s);
    on_ground(v_material, v_world, v_uv2, s);
    MarkGradients gradients = mark_gradients(v_world);
    real_surface = cross(dFdx(v_world), dFdy(v_world));
#ifdef OWN_CUT_OUT
    // Only here: the textures' mip levels and the triangle's normal need the neighbours of a pixel, also those that go. The light needs none.
    if (v_material != kNoMaterial && (faded(v_material, v_world, v_dots, push.near_fade) || (s.alpha < 0.5 && materials[v_material].cut_out != 0u))) {
        o_color = vec4(0.0);
        discard;
        return;
    }
#endif
#ifdef OWN_VIEW
    if (s.alpha < 0.5 && v_material != kNoMaterial && materials[v_material].cut_out != 0u) discard;
    vec3 shown = push.view == 1u ? s.color : push.view == 2u ? s.normal * 0.5 + 0.5 : push.view == 3u ? vec3(s.roughness) : push.view == 4u ? vec3(s.metal) : s.glow;
    o_color = vec4(shown, 1.0);
#else
    s.color = to_working(min(s.color, vec3(1.0)));       // layers and details can add up to more. The game keeps it in 8 bits until the light comes
    s.glow = to_working(s.glow);
    float exposure = push.exposure > 0.0 ? push.exposure : exposure_to_come(relative);   // that the eye goes to
    vec3 mark_light = ground_marks(v_material, v_world, gradients, exposure, s);
    float visibility = lighting.mirror.y > 0.0 ? capsule_visibility(v_world, s.normal) : 1.0;
#ifdef OWN_SURFACES
    vec3 around;
    vec4 sun;
    vec3 light = scenery_light(v_world, s, around, sun, visibility, false);
    vec3 received = light;
#else
    vec3 light = scenery_light(v_world, s, visibility, false);
#endif
    if (v_material != kNoMaterial && (materials[v_material].flags & 128u) != 0u) light += glow_left * shown_glow(s.glow, exposure);
    else light += glow_left * s.glow * lighting.scale.x;
    light += glow_left * mark_light;
    o_color = vec4(clean(light), 1.0);   // what glows can come close to the picture's largest number alone
#ifdef OWN_SURFACES
    write_surface(s, v_material, false, around, sun, received, o_color.rgb, visibility);
#endif
#endif
}
#endif
