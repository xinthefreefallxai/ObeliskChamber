// The world's vertex shader. world_baked.vert draws what pictures move and world_clear.vert see-through things, which the wind does not move: their pass
// has other push constants and another set. world.vert draws the rest.
#define OWN_NO_TEXTURES
#define OWN_VERTEX
#include "frame.glsl"
#include "material.glsl"
#ifdef OWN_CLEAR
layout(push_constant) uniform Push { uint first_material, look, people, fog; } push;   // clear.glsl
#else
#include "world_push.glsl"
#include "sway.glsl"
#endif
#ifdef OWN_BAKED
#include "baked.glsl"
layout(location = 5) in uvec2 a_pivot;
#endif
layout(location = 0) in vec4 a_position;
layout(location = 1) in vec4 a_normal;   // zero: the mesh has none
layout(location = 2) in vec4 a_uv;
layout(location = 3) in vec4 a_uv2;
layout(location = 4) in vec4 a_tangent;  // zero: the mesh has none
struct Instance { vec4 row[3]; uint material, dots, material_index, mover; };   // dots: own::Draw::dots in place of the object, and kEven or kUneven. mover may be written while this runs: do not use it
layout(std430, set = 3, binding = 0) readonly buffer Instances { Instance instances[]; };
layout(location = 0) out vec3 v_world;
layout(location = 1) out vec3 v_normal;
layout(location = 2) out vec2 v_uv;
layout(location = 3) out vec4 v_uv2;
layout(location = 4) flat out uint v_material;
layout(location = 5) flat out uint v_id;
layout(location = 6) out vec4 v_tangent;
layout(location = 7) flat out vec3 v_gust;   // the colour of a gust of wind over grass
layout(location = 8) flat out uint v_dots;
invariant gl_Position;                   // things with holes are drawn twice, own_world.cpp
void main() {
    Instance o = instances[gl_InstanceIndex];
    vec4 p = vec4(a_position.xyz, 1.0), normal = a_normal, tangent = a_tangent, uv2 = a_uv2;
#ifdef OWN_BAKED
    Baked now = baked(push.first_material + o.material_index, p.xyz, normal.xyz, tangent.xyz, uv2.xy, a_pivot);
    p.xyz = now.place;
    normal.xyz = now.normal;
    tangent.xyz = now.tangent;
    uv2 = vec4(now.color, 0.0);
#endif
    vec3 w = vec3(dot(o.row[0], p), dot(o.row[1], p), dot(o.row[2], p));
    mat3 turn = rows_for_normals(o.row[0].xyz, o.row[1].xyz, o.row[2].xyz, o.dots);
    v_normal = normal.xyz * turn;
    v_tangent = vec4(tangent.xyz * turn, dot(o.row[0].xyz, cross(o.row[1].xyz, o.row[2].xyz)) < 0.0 ? -tangent.w : tangent.w);   // mirrored: the other side
    v_uv = a_uv.xy;
    v_uv2 = uv2;
    v_material = o.material_index == kNoMaterial ? kNoMaterial : push.first_material + o.material_index;
    v_id = o.material;
    v_dots = o.dots & 0x3fffffffu;
#if defined(OWN_BAKED) || defined(OWN_CLEAR)
    v_gust = vec3(1.0);
#else
    if (v_material != kNoMaterial && (materials[v_material].flags & 16u) != 0u) {   // terrain has its uv from its place in its own space
        vec4 t = materials[v_material].extra[0];   // its size in x and z, and where it begins
        v_uv = vec2((a_position.z - t.w) / t.y, 1.0 - (a_position.x - t.z) / t.x);
    }
    if (is_card(v_material))
        w = card_to_camera(frame.clip, vec3(o.row[0].w, o.row[1].w, o.row[2].w), vec3(o.row[0].x, o.row[1].x, o.row[2].x), vec3(o.row[0].y, o.row[1].y, o.row[2].y), p.xyz);
    if (v_material != kNoMaterial && materials[v_material].sway == kSwayGrass) {
        v_uv2.w = a_position.y;   // on_ground
        // Every tuft is lit as if it stood upright, however the ground tilts and turns it: a meadow is evenly lit over hill and dale.
        v_normal = normal.xyz;
        v_tangent = tangent;
    }
    v_gust = own_sway(Air(push.wind, frame.eye.xyz, push.time, false), v_material, a_uv2.x, o.row[0], o.row[1], o.row[2], o.dots, v_tangent, w, v_normal);
#endif
    v_world = w;
    gl_Position = to_clip(w);
#ifdef OWN_CLEAR
    if ((push.fog & 4u) != 0u) {   // the camera is in this box of fog: over the whole picture, before everything, and the ways to it go through the same points
        int corner = (push.fog & 8u) != 0u ? (3 - gl_VertexIndex) % 3 : gl_VertexIndex;   // in a mirrored box the other way round, so that it faces the camera too
        vec2 at = vec2(corner == 1 ? 3.0 : -1.0, corner == 2 ? 3.0 : -1.0);
        const float kFar = 1000.0;                                                        // any: far enough for the numbers to stay exact beside the camera's place
        v_world = frame.eye.xyz + vec3(at, 1.0) * kFar * inverse(mat3(frame.clip[0].xyz, frame.clip[1].xyz, frame.clip[3].xyz));
        gl_Position = vec4(at, 1.0, 1.0);
    }
#endif
}
