// What a thing of the world takes from the ground it stands on, and how it goes in dots before the camera: for stiff things (world_surface.glsl) and for
// those that bend (characters.glsl). Needs frame.glsl and material.glsl.
#include "dots.glsl"
// Grass, stones and the feet of walls take the look of the ground they stand on, the more the nearer they are to it. The game has it in three
// textures of the place seen from above: colour, height and normal. Grass goes by the height in its own tuft, as it stands on the ground anyway.
void on_ground(uint index, vec3 place, vec4 uv2, inout Surface s) {
#ifndef OWN_NO_TEXTURES
    if (kCommon || index == kNoMaterial || materials[index].ground_color == 0u) return;
    vec4 map = materials[index].ground_place;
    vec2 uv = vec2((place.z - map.w) / map.y + 0.5, 0.5 - (place.x - map.z) / map.x);
    float height = materials[index].sway == 3u ? uv2.w : place.y - own_texture(materials[index].ground_height, uv).x;
    vec2 near = 1.0 - clamp(height * materials[index].ground_rate, 0.0, 1.0);
    near *= near;
    s.color = mix(s.color, own_texture(materials[index].ground_color, uv).rgb, near.x);
    if (materials[index].ground_normal != 0u && materials[index].sway != 3u) {   // grass takes the colour only
        vec3 n = mix(s.normal, own_texture(materials[index].ground_normal, uv).xyz * 2.0 - 1.0, near.y);
        if (dot(n, n) > 1e-12) s.normal = normalize(n);
    }
#endif
}

// Whether what is in the camera's way, or comes or goes, has a hole here. near_fade: as in world_push.glsl.
bool faded(uint index, vec3 place, uint dots, uint near_fade) {
    vec2 range = vec2(near_fade & 0xffffu, near_fade >> 16) / 256.0;
    precise vec3 way = place - frame.eye.xyz;       // as in left_near
    precise float meters = sqrt(way.x * way.x + way.y * way.y + way.z * way.z);
    precise float whole = left_near(materials[index].whole, materials[index].fades_near, range, meters, gl_FragCoord.x * frame.screen.z);
    if (materials[index].sway == 3u && dots != 0u) {   // grass where the camera is almost in it. The game says for which patches
        vec2 near = materials[index].extra[3].zw;
        float there = clamp((meters - near.x) / max(near.y - near.x, 1e-3), 0.0, 1.0);
        whole *= there * there;
    }
    return lost_dot(dots, whole);
}
