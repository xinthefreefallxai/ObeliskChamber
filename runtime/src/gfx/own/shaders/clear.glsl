// SPDX-License-Identifier: GPL-3.0-or-later
// Set 3 of the see-through parts of the world (own_world_clear.cpp). What lies behind them is a copy of the finished solid scene with its sky.
struct Look {             // GpuLook in own_world_clear.cpp, from own::ClearLook (nxrt/own_materials.h)
    vec4 shallow, deep;   // linear colour and how much of it there is
    vec2 repeat[3];       // of the waves' texture: the drift, the second and the third waves
    vec2 way[2];          // the second and the third waves' way in a second
    vec2 share;           // of the second and the third waves
    float drift, bend;    // how fast the first waves start again, and how far the current takes them
    float turns;          // of the change from one copy of the first waves to the other, for each start
    float bump;
    float roughness, mirror;   // of the surface; its reflection straight on
    float whole, fades_near;   // own::Material, for left_near
    vec3 depth;           // colour: by thickness, share of it at a flat view, power
    float refraction;
    vec3 shore;           // cover: as `depth`
    float shore_more;
    vec2 behind;          // share of the bent view's thickness; Material::indoors
    vec2 glint;           // the sun's: strength where it is looked at straight on, power
    float sky_mirror;
    uint waves, current;  // textures, 0: none
    uint kind;
    vec4 fog;             // reach, power where it is thin and where it is thick, power of the change between them
    vec4 day;             // least of the sun in shadow and on waves turned away, contrast of the waves, less mirrored at the shore
    vec4 pattern;         // of light on the ground: strength, lost in the water, level for the depth; the glint's power at the shore
    vec4 pattern_at;      // the depth where it begins, how fast it gets stronger; repeats
    uvec2 patterns;       // textures
    uint sheen;
    float people;         // own::ClearLook::people
};
layout(std430, set = 3, binding = 1) readonly buffer Looks {
    vec4 sky[17];         // from straight up to the horizon, even steps of the direction's height; w of the first: 1 when they were read
    vec4 depth;           // clip w = x / (depth - y); zw: the last part of the picture that is drawn
    vec4 time;            // seconds, unused, the exposure or an estimate of it, 1: an estimate, `last` has it if it is above 0
    vec4 near_fade;       // own::Scene::near_fade
    Look looks[];
} clear;
layout(push_constant) uniform Push {
    uint first_material;  // for world.vert
    uint look;
    uint people;          // 1: `people` was made
    uint fog;             // of the scene, on fog in a mesh: 1: by distance, 2: by height. Of a fog box: 4: the camera is in it, 8: and it is mirrored
                          // On water: 1: the ground behind it is to get the fog by distance of its own way, 2: ClearLook::replaces
    vec4 height;          // a fog box: its height at a place in the world, 0 at the bottom and 1 at the top
} push;
layout(set = 3, binding = 2) uniform sampler2D behind_color;
layout(set = 3, binding = 3) uniform sampler2D behind_depth;
layout(std430, set = 3, binding = 4) readonly buffer Exposure { float exposure; } last;   // of the picture before this one, or of this one

layout(set = 3, binding = 5) uniform sampler2D people;   // Context::surface_image: a person where alpha is a half or more. Not to be filtered

// From a colour as it is shown to the scene's units.
float shown() { return 1.0 / max(clear.time.w != 0.0 && last.exposure > 0.0 ? last.exposure : clear.time.z, 1e-9); }

// How far a depth is from the camera, along its direction.
float reach_of(float depth) { return clear.depth.x / max(depth - clear.depth.y, 1e-9); }
float behind_reach(vec2 uv) { return reach_of(textureLod(behind_depth, uv, 0.0).x); }
