#version 450
#extension GL_GOOGLE_include_directive : require
#include "frame.glsl"
// One person of a crowd: a flat picture that faces the camera, with the cell of the direction from which this person is seen.
struct Person { vec4 world[3]; vec4 colors[3]; };   // CrowdPerson in nxrt/own_crowd.h
layout(std430, set = 3, binding = 0) readonly buffer People { Person people[]; };
layout(push_constant) uniform Push {
    vec2 size, pivot;
    vec2 cells;            // around, and by height
    float pictures, first;
    float moment;          // in pictures
} push;
layout(location = 0) out vec3 v_world;
layout(location = 1) out vec3 v_uv;    // and the layer
layout(location = 2) flat out vec3 v_right;
layout(location = 3) flat out vec3 v_back;
layout(location = 4) flat out vec3 v_first;
layout(location = 5) flat out vec3 v_second;
layout(location = 6) flat out vec3 v_third;

vec3 turned(uint i, vec3 v) { return vec3(dot(people[i].world[0].xyz, v), dot(people[i].world[1].xyz, v), dot(people[i].world[2].xyz, v)); }

void main() {
    uint i = gl_InstanceIndex;
    // The camera's axes, without the lens and its jitter.
    vec3 back = -normalize(frame.clip[3].xyz), right = normalize(cross(frame.clip[1].xyz, back)), up = cross(back, right);
    vec2 corner = vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1);
    vec2 at = (corner - 0.5 - push.pivot) * push.size;
    vec3 place = vec3(people[i].world[0].w, people[i].world[1].w, people[i].world[2].w);
    v_right = turned(i, right);
    v_back = turned(i, back);
    v_world = place + turned(i, right * at.x + up * at.y);
    vec3 away = frame.eye.xyz - place;
    away /= max(length(away), 1e-6);
    float around = atan(away.x, away.z + 0.001) / 6.283185307 + people[i].colors[0].w + 2.0 - 0.5 / push.cells.x;
    vec2 cell = vec2(floor(fract(around) * push.cells.x), min(floor((away.y * 0.5 + 0.5) * push.cells.y), push.cells.y - 1.0));
    float moment = fract((push.moment + people[i].colors[2].w) / push.pictures) * push.pictures;
    v_uv = vec3((corner.x + cell.x) / push.cells.x, 1.0 - (corner.y + cell.y) / push.cells.y, min(floor(moment), push.pictures - 1.0) + push.first);
    v_first = people[i].colors[0].xyz;
    v_second = people[i].colors[1].xyz;
    v_third = people[i].colors[2].xyz;
    gl_Position = to_clip(v_world);
}
