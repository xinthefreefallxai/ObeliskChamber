#version 450
#extension GL_GOOGLE_include_directive : require
#include "frame.glsl"
#define BONE_SET 3
#include "characters_skin.glsl"
#include "characters_hull.glsl"

layout(location = 1) in vec3 a_normal;
layout(location = 4) in vec2 a_uv;
layout(location = 5) in vec4 a_uv2;
layout(location = 6) in vec4 a_edge;
layout(location = 8) in uvec4 a_surface; // material index, mask (of scenery: near_fade, as in world_push.glsl), kind, flags
layout(location = 9) in vec4 a_tint;
layout(location = 10) in vec4 a_colors[3];
layout(location = 13) in vec4 a_outline;

layout(location = 14) in vec4 a_tangent;
layout(location = 15) in vec4 a_detail;

layout(location = 0) out vec3 v_world;
layout(location = 1) out vec3 v_normal;
layout(location = 2) out vec2 v_uv;
layout(location = 3) out vec4 v_uv2;
layout(location = 4) flat out uvec4 v_surface;
layout(location = 5) flat out uint v_id;
layout(location = 15) flat out uint v_person;
layout(location = 6) flat out vec4 v_tint;
layout(location = 7) flat out vec4 v_colors[3];
layout(location = 10) flat out vec4 v_outline;

layout(location = 11) out vec4 v_tangent;
layout(location = 12) flat out vec4 v_detail;
layout(location = 13) out vec3 v_position_raw;
layout(location = 14) out vec3 v_normal_raw;
layout(location = 13, component = 3) out float v_line;    // how wide a line inside the figure is here, before the picture's alpha
layout(location = 14, component = 3) out float v_part;    // and the number of its part, 0 to 1
invariant gl_Position;                   // see-through parts that go into the depth first are drawn twice, own_characters.cpp

void main() {
    vec4 r0, r1, r2;
    vec3 position = skin_position(r0, r1, r2);
    v_world = position;
    v_normal = person_normal(r0.xyz, r1.xyz, r2.xyz, a_normal, a_pose.z);
    v_uv = a_uv;
    v_position_raw = a_position.xyz;
    v_normal_raw = a_normal;
    v_uv2 = a_uv2;
    v_surface = a_surface;
    v_person = (a_surface.z >> 8) & 255u;
    vec2 part = (a_surface.w & 8u) != 0u ? a_edge.xy : vec2(0.5, 0.0);
    v_line = part.x * float(a_surface.z >> 16) / 8192.0;
    v_surface.z &= 255u;
    v_part = v_surface.z == 4u ? 0.0 : part.y;      // hair is no part, and has a dye weight there
    if (v_surface.z == 4u) v_uv2.zw = a_edge.zy;    // hair dye weights
    if (v_surface.z == 1u) v_uv2.z = (a_surface.w & 8u) != 0u ? a_edge.z : 0.0;    // nails
    v_id = a_pose.w;
    v_tint = a_tint;
    v_colors = a_colors;
    v_outline = a_outline;
    v_tangent = to_world_tangent(r0.xyz, r1.xyz, r2.xyz, a_tangent);
    v_detail = a_detail;
    if ((a_surface.w & 4u) != 0u && dot(v_normal, v_normal) > 1e-12) {
        vec2 edge = (a_surface.w & 8u) != 0u ? a_edge.ra : vec2(0.5, 1.0);
        position = outline_position(position, v_normal, edge, float((a_surface.w >> 8) & 65535u) / 4096.0, float(a_surface.z >> 16) / 1048576.0, frame.eye.xyz);
    }
    gl_Position = to_clip(position);
}
