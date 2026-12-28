// SPDX-License-Identifier: GPL-3.0-or-later
// Read the same sorted instances as world.vert, with their descriptor set bound at 0.
layout(location = 0) in vec4 position;
struct Instance { vec4 row[3]; uint material, dots, material_index, pad; };   // pad: `mover` of the others, which may be written while this runs
layout(std430, set = 0, binding = 0) readonly buffer Instances { Instance instances[]; };
layout(push_constant) uniform Shadow { vec4 clip[3]; uint first_material; float time; float reserved[2]; vec4 wind; } push;   // time, wind: as in world_push.glsl
#ifdef OWN_BAKED
#extension GL_GOOGLE_include_directive : require
#define OWN_NO_TEXTURES
#define OWN_VERTEX
#include "material.glsl"
#include "baked.glsl"
layout(location = 1) in vec4 uv2;
layout(location = 2) in uvec2 pivot;
#endif
#ifdef OWN_SWAY
#define OWN_NO_TEXTURES
#define OWN_VERTEX
#define OWN_NO_GRASS                  // grass throws no shadow
#define OWN_PUSHES_SET 0
#include "frame.glsl"
#include "material.glsl"
#include "sway.glsl"
layout(location = 3) in vec4 uv2;
layout(location = 4) in vec4 normal;
#endif
#ifdef OWN_CUT_OUT
layout(location = 1) in vec4 uv;
layout(location = 0) out vec2 v_uv;
layout(location = 1) flat out uint v_material;
#endif

void main() {
    Instance t = instances[gl_InstanceIndex];
    vec4 p = vec4(position.xyz, 1.0);
#ifdef OWN_BAKED
    p.xyz = baked(push.first_material + t.material_index, p.xyz, vec3(0.0), vec3(0.0), uv2.xy, pivot).place;
#endif
    vec4 world = vec4(dot(t.row[0], p), dot(t.row[1], p), dot(t.row[2], p), 1.0);
#ifdef OWN_SWAY
    vec3 way = normal.xyz * rows_for_normals(t.row[0].xyz, t.row[1].xyz, t.row[2].xyz, t.dots);
    own_sway(Air(push.wind, vec3(0.0), push.time, false), push.first_material + t.material_index, uv2.x, t.row[0], t.row[1], t.row[2], t.dots, vec4(0.0), world.xyz, way);
#endif
    gl_Position = vec4(dot(push.clip[0], world), dot(push.clip[1], world), dot(push.clip[2], world), 1.0);
#ifdef OWN_CUT_OUT
    v_uv = uv.xy;
    v_material = t.material_index == 0xffffffffu ? t.material_index : push.first_material + t.material_index;
#endif
}
