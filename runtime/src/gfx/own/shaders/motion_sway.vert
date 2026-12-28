#version 450
#extension GL_GOOGLE_include_directive : require
// A solid object of the world that the wind or a person's push moves, or that turns to the camera: where world.vert puts it, with this frame's clock,
// wind, pushes and camera and with the last one's.
#include "motion_vertex.glsl"
#define OWN_NO_TEXTURES
#define OWN_VERTEX
#include "material.glsl"   // the materials are at binding 1 of set 1 here as well
#define OWN_PUSHES_BEFORE
#include "sway.glsl"
layout(location = 0) in vec4 a_position;
layout(location = 1) in vec4 a_normal;
layout(location = 2) in vec4 a_uv2;
struct Instance { vec4 row[3]; uint material, dots, material_index, before; };   // before: 0: it stands where it stood, else its number in rows, from 1
layout(std430, set = 1, binding = 0) readonly buffer Instances { Instance instances[]; };
struct Moment { vec4 wind; vec3 eye; float time; };
layout(std430, set = 1, binding = 2) readonly buffer Winds {   // Winds in own_world_motion.cpp
    Moment now, before;
    uint first_material, pad[3];
    vec4 rows[];
} winds;
vec3 bent(Moment m, bool before, vec4 r0, vec4 r1, vec4 r2, uint marks, uint material) {
    vec4 p = vec4(a_position.xyz, 1.0);
    vec3 at = vec3(dot(r0, p), dot(r1, p), dot(r2, p)), normal = a_normal.xyz * rows_for_normals(r0.xyz, r1.xyz, r2.xyz, marks);
    if (is_card(material)) at = card_to_camera(before ? frame.previous : frame.clip, vec3(r0.w, r1.w, r2.w), vec3(r0.x, r1.x, r2.x), vec3(r0.y, r1.y, r2.y), p.xyz);
    own_sway(Air(m.wind, m.eye, m.time, before), material, a_uv2.x, r0, r1, r2, marks, vec4(0.0), at, normal);   // the tangent only turns the normal
    return at;
}
void main() {
    Instance o = instances[gl_InstanceIndex];
    uint material = o.material_index == kNoMaterial ? kNoMaterial : winds.first_material + o.material_index;
    uint marks = o.dots;
    o.dots &= ~(kEven | kUneven);
    vec3 now = bent(winds.now, false, o.row[0], o.row[1], o.row[2], marks, material);
    if (o.before != 0u) {
        for (uint i = 0u; i < 3u; ++i) o.row[i] = winds.rows[3u * (o.before - 1u) + i];
        if (!was_there(o.row[0], o.row[1], o.row[2])) {
            motion_new(now);
            v_dots = o.dots;
            return;
        }
    }
    motion_position(now, bent(winds.before, true, o.row[0], o.row[1], o.row[2], marks, material));
    v_dots = o.dots;
}
